// SPDX-License-Identifier: GPL-2.0-or-later
// Host doubles of the part of IOKit that the mirror's service uses (test_mirror.cpp): objects that count, a lock that waits, threads.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define CHECK(x) do {if(!(x)) {std::fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);std::exit(1);}} while(0)

using IOReturn = int;
using UInt32 = uint32_t;
using IOOptionBits = uint32_t;
using IOByteCount = size_t;
using IODirection = unsigned;
using addr64_t = uint64_t;
using AbsoluteTime = uint64_t;
using wait_result_t = int;
// The kernel's are pointers, a Mac's own headers have numbers.
using KernelPort = void *;
#define mach_port_t KernelPort
using io_user_reference_t = uint64_t;
using OSAsyncReference64 = uint64_t[8];
struct Task;
using task_t = Task *;
using proc_t = Task *;
using thread_t = void *;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = int(0xe00002c2), kIOReturnBusy = int(0xe00002d5), kIOReturnNoResources = int(0xe00002be),
                   kIOReturnNoMemory = int(0xe00002bd), kIOReturnUnsupported = int(0xe00002c7), kIOReturnNotReady = int(0xe00002d8),
                   kIOReturnIOError = int(0xe00002ca), kIOReturnTimeout = int(0xe00002d6), kIOReturnNotPermitted = int(0xe00002e2),
                   kIOReturnAborted = int(0xe00002eb), KERN_SUCCESS = 0;
constexpr unsigned kIODirectionInOut = 3, kSecondScale = 1000000000;
constexpr int THREAD_UNINT = 0, THREAD_TIMED_OUT = 1, THREAD_AWAKENED = 0;
#define MACH_PORT_NULL nullptr
#define OSDeclareFinalStructors(name) public: name() = default; ~name() override = default; private:
#define OSDefineMetaClassAndFinalStructors(name, base)

struct Task { bool platform; const char *identity; };
inline Task kernelTask{true, "kernel"};
inline task_t kernel_task = &kernelTask;
inline thread_local task_t running;
inline task_t current_task() { return running; }
extern "C" inline proc_t current_proc() { return running; }
extern "C" inline int csproc_get_platform_binary(proc_t p) { return p->platform; }
extern "C" inline const char *cs_identity_get(proc_t p) { return p->identity; }

class OSObject {
  std::atomic<int> references{1};
public:
  static inline std::atomic<int> live{0};
  OSObject() { ++live; }
  virtual ~OSObject() { --live; }
  void retain() { ++references; }
  void release() { const int left = --references; CHECK(left >= 0); if (!left) free(); }
  int held() const { return references; }
  virtual void free() { delete this; }
};
class OSDictionary;
class OSSerialize;

class IOMemoryDescriptor : public OSObject {
public:
  uint64_t bytes = 0;
  uint64_t getLength() const { return bytes; }
};
class IOBufferMemoryDescriptor final : public IOMemoryDescriptor {
  std::vector<uint32_t> store;
public:
  static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, unsigned, size_t n, size_t)
  {
    auto *d = new IOBufferMemoryDescriptor;
    d->bytes = n;
    d->store.assign(n / 4, 0xa5a5a5a5);
    return d;
  }
  void *getBytesNoCopy() { return store.data(); }
};

struct IOLock { std::mutex mutex; std::condition_variable wake; std::atomic<std::thread::id> owner; };
inline std::atomic<bool> secondPasses{false}; // IOLockSleepDeadline's deadline is over at once
inline std::atomic<unsigned> deadlines{0};    // sleeps that had one
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { CHECK(l->owner != std::this_thread::get_id()); l->mutex.lock(); l->owner = std::this_thread::get_id(); }
inline void IOLockUnlock(IOLock *l) { CHECK(l->owner == std::this_thread::get_id()); l->owner = std::thread::id(); l->mutex.unlock(); }
inline int IOLockSleepDeadline(IOLock *l, void *, AbsoluteTime deadline, int)
{
  std::unique_lock<std::mutex> held(l->mutex, std::adopt_lock);
  l->owner = std::thread::id();
  bool passed = false;
  if (!deadline) l->wake.wait(held);
  else {
    ++deadlines;
    passed = l->wake.wait_for(held, std::chrono::milliseconds(1)) == std::cv_status::timeout && secondPasses;
  }
  l->owner = std::this_thread::get_id();
  held.release();
  return passed ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
inline int IOLockSleep(IOLock *l, void *event, int how) { return IOLockSleepDeadline(l, event, 0, how); }
inline void IOLockWakeup(IOLock *l, void *, bool) { l->wake.notify_all(); }
inline void clock_interval_to_deadline(uint32_t, uint32_t, AbsoluteTime *out) { *out = 1; }

inline std::atomic<int> threads{0};
inline int kernel_thread_start(void (*entry)(void *, wait_result_t), void *self, thread_t *)
{
  ++threads;
  std::thread([=] { running = kernel_task; entry(self, 0); --threads; }).detach();
  return KERN_SUCCESS;
}
inline void thread_deallocate(thread_t) {}
inline thread_t current_thread() { return nullptr; }
inline void thread_terminate(thread_t) {}

class IOUserClient;
class IOService : public OSObject {
  IOService *provider = nullptr;
public:
  std::map<std::string, unsigned long long> properties;
  int children = 0;
  bool registered = false, terminated = false;
  virtual bool start(IOService *) { return true; }
  bool attach(IOService *to) { provider = to; ++to->children; return true; }
  void detach(IOService *from) { CHECK(from == provider); provider = nullptr; --from->children; }
  IOService *getProvider() const { return provider; }
  void registerService() { registered = true; }
  virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnUnsupported; }
  virtual bool serializeProperties(OSSerialize *) const { return true; }
  void setProperty(const char *key, unsigned long long value, unsigned) { properties[key] = value; }
  bool terminate() { terminated = true; return true; }
};
struct IOExternalMethodDispatch;
struct IOExternalMethodArguments {
  const uint64_t *scalarInput;
  uint32_t scalarInputCount;
  const void *structureInput;
  uint32_t structureInputSize;
  void *structureInputDescriptor;
  uint64_t *scalarOutput;
  uint32_t scalarOutputCount;
  void *structureOutput;
  uint32_t structureOutputSize;
  void *structureOutputDescriptor;
};
struct Told { uint64_t context, info; IOReturn status; };
inline std::mutex toldLock;
inline std::vector<Told> told;
inline std::atomic<int> portsReleased{0};
class IOUserClient : public IOService {
public:
  bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
  virtual IOReturn registerNotificationPort(mach_port_t, UInt32, io_user_reference_t) { return kIOReturnUnsupported; }
  virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) { return kIOReturnUnsupported; }
  virtual IOReturn clientClose() { return kIOReturnUnsupported; }
  static void setAsyncReference64(uint64_t *reference, mach_port_t port, uint64_t callback, uint64_t context, task_t)
  {
    reference[0] = uint64_t(port);
    reference[1] = callback;
    reference[2] = context;
  }
  static IOReturn sendAsyncResult64(uint64_t *reference, IOReturn status, io_user_reference_t *values, uint32_t count)
  {
    CHECK(reference[0] && reference[1] && count == 1);
    std::lock_guard<std::mutex> held(toldLock);
    told.push_back({reference[2], values[0], status});
    return kIOReturnSuccess;
  }
  static void releaseNotificationPort(mach_port_t) { ++portsReleased; }
};
