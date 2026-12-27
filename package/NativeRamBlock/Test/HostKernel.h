// SPDX-License-Identifier: BSD-2-Clause-Patent
// The part of the kernel's interface NativeRamBlock.cpp uses, on the host, so a test can link the whole driver (staging-lifetime.sh
// gives it this file for every <...> header of the kernel's). Memory is counted, threads and locks are real, the service plane is empty.
#pragma once
#include <sys/types.h>
#ifdef __linux__
#include <sys/sysmacros.h>   // makedev()
#endif
#include <sys/param.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cassert>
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

using IOReturn = int;
using IOOptionBits = uint32_t;
using UInt32 = uint32_t;
using UInt64 = unsigned long long;
using AbsoluteTime = uint64_t;
using vm_size_t = size_t;
using wait_result_t = int;
using kern_return_t = int;
using IOStorageUnmapOptions = uint32_t;
struct IOBlockStorageDeviceExtent { uint64_t blockStart, blockCount; };
enum : int {
  KERN_SUCCESS = 0, kIOReturnSuccess = 0, kIOReturnError = -1, kIOReturnUnsupported = -2, kIOReturnNotReady = -3, kIOReturnIOError = -4,
  kIOReturnBadArgument = -5, kIOReturnNoMemory = -6, kIOReturnNoResources = -7, kIOPMAckImplied = 0
};
enum { THREAD_UNINT = 0, THREAD_TIMED_OUT = 1, THREAD_AWAKENED = 0 };
enum { kIODirectionIn = 1, kIODirectionOut = 2 };
enum { kIOStorageOptionForceUnitAccess = 1, kIOStorageSynchronizeOptionBarrier = 2 };
enum : uint32_t { kIOMessageSystemWillPowerOff = 1, kIOMessageSystemWillRestart = 2 };
enum { kMillisecondScale = 1000000 };
#define IOMin(a, b) std::min<unsigned>(a, b)

// Memory: every live allocation with its size. `aligned`: IOMallocAligned's, where the staging memory is.
struct HostMemory {
  std::mutex lock;
  std::map<void *, std::pair<size_t, bool>> live;
  size_t bytes = 0, aligned = 0, peak = 0;
};
inline HostMemory hostMemory;
inline void *hostAlloc(size_t bytes, size_t align, bool zero, bool aligned) {
  void *p = nullptr;
  if (align <= 16) p = malloc(bytes);
  else if (posix_memalign(&p, align, bytes)) return nullptr;
  if (!p) return nullptr;
  if (zero) memset(p, 0, bytes);
  std::lock_guard<std::mutex> hold(hostMemory.lock);
  hostMemory.live[p] = {bytes, aligned};
  hostMemory.bytes += bytes;
  if (aligned) hostMemory.aligned += bytes;
  hostMemory.peak = std::max(hostMemory.peak, hostMemory.bytes);
  return p;
}
inline void hostFree(void *p, size_t bytes, bool aligned) {
  {
    std::lock_guard<std::mutex> hold(hostMemory.lock);
    const auto it = hostMemory.live.find(p);
    assert(it != hostMemory.live.end() && it->second.first == bytes && it->second.second == aligned);
    hostMemory.live.erase(it);
    hostMemory.bytes -= bytes;
    if (aligned) hostMemory.aligned -= bytes;
  }
  free(p);
}
inline void *IOMalloc(size_t n) { return hostAlloc(n, 16, false, false); }
inline void *IOMallocData(size_t n) { return hostAlloc(n, 16, false, false); }
inline void *IOMallocZero(size_t n) { return hostAlloc(n, 16, true, false); }
inline void *IOMallocAligned(size_t n, size_t align) { return hostAlloc(n, align, false, true); }
inline void IOFree(void *p, size_t n) { hostFree(p, n, false); }
inline void IOFreeData(void *p, size_t n) { hostFree(p, n, false); }
inline void IOFreeAligned(void *p, size_t n) { hostFree(p, n, true); }
inline bool hostLog = getenv("HOST_KERNEL_LOG") != nullptr;
__attribute__((format(printf, 1, 2))) inline void IOLog(const char *format, ...) {
  if (!hostLog) return;
  va_list ap;
  va_start(ap, format);
  vprintf(format, ap);
  va_end(ap);
}

struct IOLock { std::mutex mutex; std::condition_variable wake; };
inline std::atomic<int> hostLocks{0};
inline IOLock *IOLockAlloc() { ++hostLocks; return new IOLock; }
inline void IOLockFree(IOLock *l) { --hostLocks; delete l; }
inline void IOLockLock(IOLock *l) { l->mutex.lock(); }
inline void IOLockUnlock(IOLock *l) { l->mutex.unlock(); }
inline int IOLockSleep(IOLock *l, void *, int) {
  std::unique_lock<std::mutex> hold(l->mutex, std::adopt_lock);
  l->wake.wait(hold);
  hold.release();
  return THREAD_AWAKENED;
}
inline int IOLockSleepDeadline(IOLock *l, void *, uint64_t, int) {
  std::unique_lock<std::mutex> hold(l->mutex, std::adopt_lock);
  const bool late = l->wake.wait_for(hold, std::chrono::milliseconds(10)) == std::cv_status::timeout;
  hold.release();
  return late ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
inline void IOLockWakeup(IOLock *l, void *, bool) { l->wake.notify_all(); }
inline void IOSleep(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
inline uint64_t mach_absolute_time() {
  return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
}
inline void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) { *ns = ticks; }
inline void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *deadline) { *deadline = 0; }
using thread_t = void *;
inline kern_return_t kernel_thread_start(void (*entry)(void *, wait_result_t), void *context, thread_t *) {
  std::thread(entry, context, 0).detach();
  return KERN_SUCCESS;
}
inline void thread_deallocate(thread_t) {}

inline std::map<std::string, uint64_t> hostBootArgs;
inline bool PE_parse_boot_argn(const char *name, void *value, int size) {
  const auto it = hostBootArgs.find(name);
  if (it == hostBootArgs.end()) return false;
  memcpy(value, &it->second, static_cast<size_t>(size));
  return true;
}
inline bool PE_parse_boot_arg_str(const char *, char *, int) { return false; }
inline uint64_t max_mem = 0, gDramBase = 0;
extern "C" { inline uint64_t vm_global_user_wire_limit = 4ULL << 30; }
inline uintptr_t ml_static_ptovirt(uint64_t) { return 0; }

struct sysctl_req { void *newptr = nullptr; std::string out; };
struct sysctl_oid {
  void *oid_parent; int oid_number, oid_kind; void *oid_arg1; int oid_arg2; const char *oid_name;
  int (*oid_handler)(sysctl_oid *, void *, int, sysctl_req *); const char *oid_fmt, *oid_descr; int oid_version, oid_refcnt;
};
#define SYSCTL_DECL(x) static int sysctl_##x##_children
#ifndef NODEV
#define NODEV (static_cast<dev_t>(-1))
#endif
enum { OID_AUTO = -1, CTLFLAG_OID2 = 1, CTLFLAG_LOCKED = 2, CTLTYPE_INT = 4, CTLTYPE_STRING = 8, CTLFLAG_RW = 16, CTLFLAG_RD = 32,
       SYSCTL_OID_VERSION = 1 };
inline void sysctl_register_oid(sysctl_oid *) {}
inline void sysctl_unregister_oid(sysctl_oid *) {}
inline int sysctl_handle_int(sysctl_oid *, void *value, int, sysctl_req *req) {
  if (req->newptr) memcpy(value, req->newptr, sizeof(int));
  return 0;
}
inline int SYSCTL_OUT(sysctl_req *req, const void *p, size_t n) { req->out.assign(static_cast<const char *>(p), n - 1); return 0; }

struct OSObject {
  std::atomic<int> references{1};
  virtual ~OSObject() = default;
  void retain() { ++references; }
  void release() { if (--references == 0) free(); }
  virtual void free() { delete this; }
};
#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
#define OSDeclareDefaultStructors(name) public: name() = default;
#define OSDefineMetaClassAndStructors(name, super)
struct OSBoolean : OSObject {};
inline OSBoolean *const kOSBooleanTrue = new OSBoolean;
struct OSData : OSObject { unsigned getLength() { return 0; } const void *getBytesNoCopy() { return nullptr; } };
struct OSString : OSObject {
  static OSString *withCString(const char *) { return new OSString; }
  const char *getCStringNoCopy() { return ""; }
  unsigned getLength() { return 0; }
};
struct OSNumber : OSObject { uint32_t unsigned32BitValue() { return 0; } uint64_t unsigned64BitValue() { return 0; } };
struct OSDictionary : OSObject {
  static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
  template<class T> bool setObject(const char *, T *) { return true; }
};
struct OSIterator : OSObject { OSObject *getNextObject() { return nullptr; } };
struct IOPMPowerState {};
struct IORegistryEntry : OSObject {
  static IORegistryEntry *fromPath(const char *, const void *) { return nullptr; }
  OSObject *getProperty(const char *) { return nullptr; }
  template<class... T> bool setProperty(const char *, T...) { return true; }
};
inline const void *gIODTPlane = nullptr;
struct IOService : IORegistryEntry {
  static OSDictionary *resourceMatching(const char *) { return nullptr; }
  static OSDictionary *serviceMatching(const char *) { return nullptr; }
  static IOService *waitForMatchingService(OSDictionary *) { return nullptr; }
  static OSIterator *getMatchingServices(OSDictionary *) { return nullptr; }
  virtual bool start(IOService *) { return true; }
  virtual void stop(IOService *) {}
  virtual void systemWillShutdown(IOOptionBits) {}
  virtual IOReturn setPowerState(unsigned long, IOService *) { return 0; }
  IOService *getProvider() { return nullptr; }
  IOService *getPMRootDomain() { return nullptr; }
  void registerService() {}
  void PMinit() {}
  void PMstop() {}
  IOReturn addPowerChild(IOService *) { return 0; }
  IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { return 0; }
  void changePowerStateTo(unsigned long) {}
};
struct IOMemoryDescriptor : OSObject {
  uint8_t *data;
  uint64_t length;
  int direction;
  IOMemoryDescriptor(uint8_t *p, uint64_t n, int d) : data(p), length(n), direction(d) {}
  uint64_t getLength() const { return length; }
  int getDirection() const { return direction; }
  uint64_t readBytes(uint64_t at, void *p, uint64_t n) { memcpy(p, data + at, n); return n; }
  uint64_t writeBytes(uint64_t at, const void *p, uint64_t n) { memcpy(data + at, p, n); return n; }
};
struct IOStorageAttributes { IOOptionBits options; };
struct IOStorageCompletion { void *target; void (*action)(void *, void *, IOReturn, UInt64); void *parameter; };
struct IOBlockStorageDevice : IOService {
  virtual IOReturn doEjectMedia() = 0;
  virtual IOReturn doFormatMedia(UInt64) = 0;
  virtual UInt32 doGetFormatCapacities(UInt64 *, UInt32) const = 0;
  virtual char *getVendorString() = 0;
  virtual char *getProductString() = 0;
  virtual char *getRevisionString() = 0;
  virtual char *getAdditionalDeviceInfoString() = 0;
  virtual IOReturn reportBlockSize(UInt64 *) = 0;
  virtual IOReturn reportEjectability(bool *) = 0;
  virtual IOReturn reportMaxValidBlock(UInt64 *) = 0;
  virtual IOReturn reportMediaState(bool *, bool *) = 0;
  virtual IOReturn reportRemovability(bool *) = 0;
  virtual IOReturn reportWriteProtection(bool *) = 0;
  virtual IOReturn doSynchronizeCache() = 0;
  virtual IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) = 0;
  virtual IOReturn getWriteCacheState(bool *) = 0;
  virtual IOReturn setWriteCacheState(bool) = 0;
  virtual IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) = 0;
  virtual IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOStorageUnmapOptions) = 0;
};
#define kIOBSDKey ""
#define kIOBSDNameKey ""
#define kIOBSDMajorKey ""
#define kIOBSDMinorKey ""
#define kIOStorageFeatureUnmap ""
#define kIOStorageFeaturesKey ""
#define kIOBlockStorageDeviceWriteCacheStateKey ""
#define kIOMaximumByteCountReadKey ""
#define kIOMaximumByteCountWriteKey ""
#define kIOMaximumBlockCountReadKey ""
#define kIOMaximumBlockCountWriteKey ""
#define kIOMaximumSegmentCountReadKey ""
#define kIOMaximumSegmentCountWriteKey ""
#define kIOMaximumSegmentByteCountReadKey ""
#define kIOMaximumSegmentByteCountWriteKey ""

struct SHA256_CTX {};
inline void SHA256_Init(SHA256_CTX *) {}
inline void SHA256_Update(SHA256_CTX *, const void *, size_t) {}
inline void SHA256_Final(uint8_t *out, SHA256_CTX *) { memset(out, 0, 32); }
namespace pianodisk {
inline constexpr const char *kVendor = "";
inline bool publish(IOService *, const char *, const char *) { return false; }
}
namespace pianopower {
enum : unsigned long { kOff = 0, kOn = 1, kStateCount = 2 };
inline IOPMPowerState *powerStates() { return nullptr; }
inline IOReturn cancelSystemSleep(const char *, const char *) { return 0; }
}
namespace pianoram {
struct Gate { unsigned long long top = 0; };
inline Gate gate() { return {}; }
inline bool bytesManaged(uint64_t, uint64_t) { return false; }
}
namespace pianolog { inline bool verboseByName() { return false; } }
