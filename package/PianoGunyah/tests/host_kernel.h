// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU-piano contributors. All rights reserved.
// As much of XNU and IOKit as PianoGunyah calls, on threads of the host: waits that a wake-up, a deadline or a signal ends, counted
// objects, and physical pages with an owner. A page that is freed, written or handed over by one who does not own it ends the test.
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#define CHECK(x) ((x) ? (void)0 : hostFail(__FILE__, __LINE__, #x))
[[noreturn]] inline void hostFail(const char *file, int line, const char *what)
{
  fprintf(stderr, "%s:%d: %s\n", file, line, what);
  abort();
}

// ------------------------------------------------------------------------------------------------------------------- types
typedef int IOReturn, kern_return_t, boolean_t, wait_result_t, wait_interrupt_t;
typedef uint32_t IOOptionBits, UInt32, ppnum_t;
typedef uint64_t vm_size_t, IOByteCount, IOPhysicalAddress;
typedef void *event_t, *task_t;
struct IOAddressRange {
  uint64_t address, length;
};
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnError = 0x2bc, kIOReturnNoMemory = 0x2bd, kIOReturnNoResources = 0x2be,
                   kIOReturnIPCError = 0x2bf, kIOReturnNotPrivileged = 0x2c1, kIOReturnBadArgument = 0x2c2,
                   kIOReturnExclusiveAccess = 0x2c5, kIOReturnUnsupported = 0x2c7, kIOReturnVMError = 0x2c8,
                   kIOReturnIOError = 0x2ca, kIOReturnBusy = 0x2d5, kIOReturnTimeout = 0x2d6, kIOReturnNotReady = 0x2d8,
                   kIOReturnNoInterrupt = 0x2df,
                   kIOReturnMessageTooLarge = 0x2e1, kIOReturnDeviceError = 0x2e9, kIOReturnOverrun = 0x2e8,
                   kIOReturnNotResponding = 0x2ed, kIOReturnNotFound = 0x2f0;
constexpr int KERN_SUCCESS = 0, KERN_NO_SPACE = 3, KERN_FAILURE = 5;
constexpr IOReturn kIOPMAckImplied = 0;
constexpr wait_result_t THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1, THREAD_INTERRUPTED = 2;
constexpr wait_interrupt_t THREAD_UNINT = 0, THREAD_ABORTSAFE = 2;
#define THREAD_CONTINUE_NULL nullptr
#define NSEC_PER_SEC 1000000000ull
constexpr uint32_t kMicrosecondScale = 1000, kMillisecondScale = 1000000;
#define IOMin(a, b) ((a) < (b) ? (a) : (b))

// ------------------------------------------------------------------------------------------------------------------ threads
struct HostThread {
  std::condition_variable cv;
  event_t event = nullptr;
  uint64_t deadline = 0;
  bool waiting = false, aborted = false;
  wait_interrupt_t interruptible = THREAD_UNINT;
  wait_result_t result = THREAD_AWAKENED;
  HostThread();
  ~HostThread();
};
typedef HostThread *thread_t;
inline std::mutex gWaits;
inline std::set<HostThread *> gThreads;
inline HostThread::HostThread() { std::lock_guard<std::mutex> held(gWaits); gThreads.insert(this); }
inline HostThread::~HostThread() { std::lock_guard<std::mutex> held(gWaits); gThreads.erase(this); }
inline thread_t current_thread() { static thread_local HostThread self; return &self; }
inline uint64_t mach_absolute_time()
{
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline void clock_interval_to_absolutetime_interval(uint32_t n, uint32_t scale, uint64_t *out) { *out = uint64_t(n) * scale; }
inline void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *out) { *out = mach_absolute_time() + uint64_t(n) * scale; }
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
inline void clock_absolutetime_interval_to_deadline(uint64_t n, uint64_t *out) { *out = mach_absolute_time() + n; }

inline wait_result_t assert_wait_deadline(event_t event, wait_interrupt_t interruptible, uint64_t deadline)
{
  HostThread *t = current_thread();
  std::lock_guard<std::mutex> held(gWaits);
  CHECK(!t->waiting);
  t->event = event;
  t->interruptible = interruptible;
  t->deadline = deadline;
  t->waiting = !(interruptible != THREAD_UNINT && t->aborted);
  t->result = THREAD_INTERRUPTED;
  return t->result;
}
inline kern_return_t clear_wait(thread_t t, wait_result_t result)
{
  std::lock_guard<std::mutex> held(gWaits);
  t->waiting = false;
  t->result = result;
  return KERN_SUCCESS;
}
inline wait_result_t thread_block(void *)
{
  HostThread *t = current_thread();
  std::unique_lock<std::mutex> held(gWaits);
  while (t->waiting) {
    if (!t->deadline) {
      t->cv.wait(held);
    } else if (mach_absolute_time() >= t->deadline) {
      t->waiting = false;
      t->result = THREAD_TIMED_OUT;
    } else {
      t->cv.wait_for(held, std::chrono::nanoseconds(t->deadline - mach_absolute_time() + 1));
    }
  }
  return t->result;
}
inline void thread_wakeup(event_t event)
{
  std::lock_guard<std::mutex> held(gWaits);
  for (HostThread *t : gThreads)
    if (t->waiting && t->event == event) {
      t->waiting = false;
      t->result = THREAD_AWAKENED;
      t->cv.notify_all();
    }
}
// What a signal does, SIGKILL included.
inline void hostAbort(HostThread *t)
{
  std::lock_guard<std::mutex> held(gWaits);
  t->aborted = true;
  if (t->waiting && t->interruptible != THREAD_UNINT) {
    t->waiting = false;
    t->result = THREAD_INTERRUPTED;
    t->cv.notify_all();
  }
}
inline std::atomic<bool> gThreadFails{false};
inline kern_return_t kernel_thread_start(void (*body)(void *, wait_result_t), void *context, thread_t *out)
{
  if (gThreadFails) return KERN_FAILURE;
  std::thread([=] { body(context, 0); }).detach();
  *out = nullptr;
  return KERN_SUCCESS;
}
inline void thread_deallocate(thread_t) {}
inline void thread_terminate(thread_t) {}   // the body returns after it

struct IOLock {
  std::mutex m;
};
typedef IOLock IOSimpleLock;
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->m.lock(); }
inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }
inline IOSimpleLock *IOSimpleLockAlloc() { return new IOLock; }
inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
inline void IOSimpleLockLock(IOSimpleLock *l) { l->m.lock(); }
inline void IOSimpleLockUnlock(IOSimpleLock *l) { l->m.unlock(); }
inline int IOLockSleepDeadline(IOLock *l, void *event, uint64_t deadline, wait_interrupt_t interruptible)
{
  assert_wait_deadline(event, interruptible, deadline);
  l->m.unlock();
  const int r = thread_block(nullptr);
  l->m.lock();
  return r;
}
inline int IOLockSleep(IOLock *l, void *event, wait_interrupt_t interruptible)
{
  return IOLockSleepDeadline(l, event, 0, interruptible);
}
inline void IOLockWakeup(IOLock *, void *event, bool) { thread_wakeup(event); }

typedef void *thread_call_param_t;
struct HostCall {
  void (*body)(void *, void *);
  void *context;
  std::mutex m;
  uint64_t serial = 0;
};
typedef HostCall *thread_call_t;
inline thread_call_t thread_call_allocate(void (*body)(void *, void *), void *context) { return new HostCall{body, context, {}, 0}; }
inline bool thread_call_free(thread_call_t c) { delete c; return true; }
inline bool thread_call_enter_delayed(thread_call_t c, uint64_t deadline)
{
  std::lock_guard<std::mutex> held(c->m);
  const uint64_t serial = ++c->serial;
  std::thread([=] {
    const uint64_t now = mach_absolute_time();
    if (deadline > now) std::this_thread::sleep_for(std::chrono::nanoseconds(deadline - now));
    {
      std::lock_guard<std::mutex> again(c->m);
      if (c->serial != serial) return;
    }
    c->body(c->context, nullptr);
  }).detach();
  return true;
}
inline bool thread_call_cancel(thread_call_t c) { std::lock_guard<std::mutex> held(c->m); ++c->serial; return true; }

// ------------------------------------------------------------------------------------------------------------------- memory
inline std::atomic<int> gAllocationsLeft{-1};   // that succeed until one fails; -1 all
inline std::atomic<int> gAllocations{0};
inline bool hostAllocates()
{
  ++gAllocations;
  int left = gAllocationsLeft;
  if (left < 0) return true;
  gAllocationsLeft = left - 1 < 0 ? -1 : left - 1;
  return left != 0;
}
inline std::atomic<int64_t> gHeap{0};   // bytes from IONew and IONewData
inline void *hostNew(size_t bytes)
{
  if (!hostAllocates()) return nullptr;
  gHeap += int64_t(bytes);
  void *p = malloc(bytes);
  memset(p, 0xa5, bytes);
  return p;
}
inline void hostDelete(void *p, size_t bytes)
{
  gHeap -= int64_t(bytes);
  free(p);
}
#define IONew(type, n) static_cast<type *>(hostNew(sizeof(type) * (n)))
template <class T>
inline T *hostNewZero(size_t n)
{
  void *p = hostNew(sizeof(T) * n);
  if (p) memset(p, 0, sizeof(T) * n);
  return static_cast<T *>(p);
}
#define IONewZero(type, n) hostNewZero<type>(n)
#define IODelete(p, type, n) hostDelete(p, sizeof(type) * (n))
#define IONewData IONew
#define IODeleteData IODelete
#define bzero(p, n) memset(static_cast<void *>(p), 0, n)
inline bool gTalk = false;
inline void IOLog(const char *format, ...)
{
  if (!gTalk) return;
  va_list list;
  va_start(list, format);
  vfprintf(stderr, format, list);
  va_end(list);
}

enum class Owner : uint8_t { free, host, lent, shared };
struct vm_page {
  vm_page *next;
  Owner owner;
  uint16_t vm;
};
constexpr uint32_t page_shift = 14;
constexpr uint64_t page_size = 1ull << page_shift, kArena = 128ull << 20, kPages = kArena >> page_shift, kPhysical = 0x880000000ull;
inline uint64_t max_mem = kArena;
inline vm_page gPages[kPages];
inline uint8_t *gMemory = static_cast<uint8_t *>(calloc(kArena, 1));
inline std::mutex gPhysical;
inline uint64_t gLargest = kArena;   // the largest contiguous run there is
inline int64_t wiredPages()
{
  std::lock_guard<std::mutex> held(gPhysical);
  int64_t n = 0;
  for (const vm_page &p : gPages) n += p.owner != Owner::free;
  return n;
}
inline int64_t pagesOf(Owner owner)
{
  std::lock_guard<std::mutex> held(gPhysical);
  int64_t n = 0;
  for (const vm_page &p : gPages) n += p.owner == owner;
  return n;
}
inline uint64_t hostRun(uint64_t bytes, uint64_t alignment)   // an index, kPages without one
{
  CHECK(bytes && bytes % page_size == 0);
  if (bytes > gLargest) return kPages;
  const uint64_t n = bytes >> page_shift, step = alignment >> page_shift;
  std::lock_guard<std::mutex> held(gPhysical);
  for (uint64_t at = 0; at + n <= kPages; at += step) {
    uint64_t i = 0;
    while (i < n && gPages[at + i].owner == Owner::free) ++i;
    if (i < n) continue;
    for (i = 0; i < n; ++i) gPages[at + i] = {i + 1 < n ? &gPages[at + i + 1] : nullptr, Owner::host, 0};
    return at;
  }
  return kPages;
}
inline void hostRelease(vm_page *page)
{
  std::lock_guard<std::mutex> held(gPhysical);
  CHECK(page->owner == Owner::host);   // neither free already nor still the guest's
  page->owner = Owner::free;
}
// The host's own access: what is lent is not there for it.
inline void hostTouch(uint64_t pa, uint64_t bytes)
{
  std::lock_guard<std::mutex> held(gPhysical);
  CHECK(pa >= kPhysical && bytes && pa + bytes <= kPhysical + kArena);
  for (uint64_t i = (pa - kPhysical) >> page_shift; i <= (pa - kPhysical + bytes - 1) >> page_shift; ++i)
    CHECK(gPages[i].owner == Owner::host || gPages[i].owner == Owner::shared);
}
extern "C" inline kern_return_t cpm_allocate(vm_size_t size, vm_page **list, ppnum_t max, ppnum_t mask, boolean_t wire, int flags)
{
  CHECK(!max && wire && flags == 0x80 && (uint64_t(mask) + 1) << page_shift == size);
  const uint64_t at = hostAllocates() ? hostRun(size, size) : kPages;
  if (at == kPages) return KERN_NO_SPACE;
  memset(gMemory + (at << page_shift), 0, size);
  *list = &gPages[at];
  return KERN_SUCCESS;
}
extern "C" inline vm_page *vm_page_get_next(vm_page *p) { return p->next; }
extern "C" inline ppnum_t vm_page_get_phys_page(vm_page *p) { return ppnum_t((kPhysical >> page_shift) + uint64_t(p - gPages)); }
extern "C" inline void vm_page_free_unlocked(vm_page *p) { hostRelease(p); }

// ------------------------------------------------------------------------------------------------------------------ objects
inline std::atomic<int> gObjects{0};
struct OSObject {
  std::atomic<int> count{1};
  static void *operator new(size_t n) { return calloc(1, n); }
  static void operator delete(void *p) { ::free(p); }
  OSObject() { ++gObjects; }
  virtual ~OSObject() { --gObjects; }
  virtual void free() { delete this; }
  void retain() { CHECK(count++ > 0); }
  void release()
  {
    const int before = count--;
    CHECK(before > 0);
    if (before == 1) free();
  }
  int getRetainCount() const { return count; }
};
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
#define OSDynamicCast(type, p) dynamic_cast<type *>(p)
#define OSDeclareFinalStructors(name) public: static constexpr const char *kHostName = #name
#define OSDefineMetaClassAndFinalStructors(name, super) static_assert(sizeof(name) >= sizeof(super))
struct OSDictionary : OSObject {};
struct OSData : OSObject {
  std::vector<uint8_t> bytes;
  const void *getBytesNoCopy() const { return bytes.data(); }
  unsigned getLength() const { return unsigned(bytes.size()); }
};
inline void *const kOSBooleanFalse = nullptr;

constexpr IOOptionBits kIODirectionOut = 2, kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 0x10, kIOMemoryMapperNone = 0x800,
                       kIOMemoryKernelUserShared = 0x10000, kIOMemoryIncoherentIOFlush = 1;
inline const task_t kernel_task = nullptr;
struct IOMemoryDescriptor : OSObject {
  std::vector<IOAddressRange> ranges;
  std::vector<uint8_t> user;   // a caller's own bytes instead
  uint64_t flushed = 0;
  static IOMemoryDescriptor *withAddressRanges(IOAddressRange *list, uint32_t n, IOOptionBits, task_t)
  {
    if (!hostAllocates()) return nullptr;
    IOMemoryDescriptor *d = new IOMemoryDescriptor;
    d->ranges.assign(list, list + n);
    return d;
  }
  uint64_t getLength() const
  {
    uint64_t n = user.size();
    for (const IOAddressRange &r : ranges) n += r.length;
    return n;
  }
  template <class Each>
  uint64_t walk(uint64_t at, uint64_t bytes, Each each)
  {
    uint64_t done = 0;
    for (const IOAddressRange &r : ranges) {
      if (at >= r.length) { at -= r.length; continue; }
      const uint64_t n = IOMin(r.length - at, bytes - done);
      if (n) each(r.address + at, done, n);
      done += n;
      at = 0;
      if (done == bytes) break;
    }
    return done;
  }
  uint64_t writeBytes(uint64_t at, const void *from, uint64_t bytes)
  {
    return walk(at, bytes, [&](uint64_t pa, uint64_t done, uint64_t n) {
      hostTouch(pa, n);
      memcpy(gMemory + (pa - kPhysical), static_cast<const uint8_t *>(from) + done, n);
    });
  }
  uint64_t readBytes(uint64_t at, void *to, uint64_t bytes)
  {
    CHECK(prepared);
    if (at + bytes > user.size()) return 0;
    memcpy(to, user.data() + at, bytes);
    return bytes;
  }
  IOReturn performOperation(IOOptionBits what, uint64_t at, uint64_t bytes)
  {
    CHECK(what == kIOMemoryIncoherentIOFlush);
    if (!hostAllocates()) return kIOReturnVMError;
    CHECK(walk(at, bytes, [&](uint64_t pa, uint64_t, uint64_t n) { hostTouch(pa, n); }) == bytes);
    flushed += bytes;
    return kIOReturnSuccess;
  }
  int prepared = 0;
  IOReturn prepare(IOOptionBits) { ++prepared; return kIOReturnSuccess; }
  IOReturn complete(IOOptionBits) { CHECK(prepared-- > 0); return kIOReturnSuccess; }
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
  static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits options, uint64_t bytes, uint64_t alignment)
  {
    CHECK(options & kIOMemoryPhysicallyContiguous);
    const uint64_t at = hostAllocates() ? hostRun(bytes, alignment) : kPages;
    if (at == kPages) return nullptr;
    IOBufferMemoryDescriptor *d = new IOBufferMemoryDescriptor;
    d->ranges = {{kPhysical + (at << page_shift), bytes}};
    return d;
  }
  uint64_t getPhysicalSegment(uint64_t at, uint64_t *, IOOptionBits) { return ranges[0].address + at; }
  void *getBytesNoCopy() { return gMemory + (ranges[0].address - kPhysical); }
  void free() override
  {
    for (uint64_t i = 0; i < ranges[0].length >> page_shift; ++i) hostRelease(&gPages[((ranges[0].address - kPhysical) >> page_shift) + i]);
    IOMemoryDescriptor::free();
  }
};

// ---------------------------------------------------------------------------------------------------------- services, clients
inline OSData *gProperty;   // /chosen gunyah-resource-manager
inline void *const gIODTPlane = nullptr;
struct IORegistryEntry : OSObject {
  static IORegistryEntry *fromPath(const char *path, void *)
  {
    CHECK(!strcmp(path, "/chosen"));
    return new IORegistryEntry;
  }
  OSObject *copyProperty(const char *name)
  {
    CHECK(!strcmp(name, "gunyah-resource-manager"));
    if (gProperty) gProperty->retain();
    return gProperty;
  }
};
struct IOUserClient;
struct IOService : OSObject {
  std::atomic<bool> registered{false};
  virtual bool start(IOService *) { return true; }
  virtual IOReturn setPowerState(unsigned long, IOService *) { return 0; }
  virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnUnsupported; }
  void registerService() { registered = true; }
  bool attach(IOService *) { return hostAllocates(); }
  void detach(IOService *) {}
  bool terminate(IOOptionBits = 0) { return true; }
  void PMstop() {}
  bool setProperty(const char *, void *) { return true; }
};
#define kIOUserClientDefaultLockingKey "IOUserClientDefaultLocking"
#define kIOUserClientEntitlementsKey "IOUserClientEntitlements"
#define kIOClientPrivilegeAdministrator "root"
struct IOExternalMethodDispatch;
struct IOExternalMethodArguments {
  const uint64_t *scalarInput;
  uint32_t scalarInputCount;
  const void *structureInput;
  uint32_t structureInputSize;
  IOMemoryDescriptor *structureInputDescriptor;
  uint64_t *scalarOutput;
  uint32_t scalarOutputCount;
  uint32_t structureOutputSize;
  IOMemoryDescriptor *structureOutputDescriptor;
};
struct IOUserClient : IOService {
  static IOReturn clientHasPrivilege(void *security, const char *) { return security ? kIOReturnSuccess : kIOReturnNotPrivileged; }
  virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
  virtual IOReturn clientClose() { return 0; }
  virtual IOReturn clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) { return kIOReturnUnsupported; }
  virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) { return kIOReturnUnsupported; }
};

namespace pianopower {
enum : unsigned long { kOff = 0, kOn = 1 };
inline IOReturn join(IOService *) { return kIOReturnSuccess; }
}   // namespace pianopower

// --------------------------------------------------------------------------------------------- the kernel's interrupts and idle
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
extern "C" int piano_cpuidle_latency_hold(uint32_t us);
extern "C" void piano_cpuidle_latency_release(int handle);
namespace pianoirq {
inline uint32_t generation(const volatile uint32_t *gen) { return __atomic_load_n(gen, __ATOMIC_ACQUIRE); }
inline void kick(volatile uint32_t *gen)
{
  __atomic_add_fetch(gen, 1, __ATOMIC_RELEASE);
  thread_wakeup((event_t)(uintptr_t)gen);
}
}   // namespace pianoirq
