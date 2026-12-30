// SPDX-License-Identifier: GPL-2.0-or-later
// The kernel and IOKit names PianoThermal.cpp uses, for thermal_stall.cpp: the whole driver is compiled on the host as it ships.
// test_thermal_stall.py puts it in front of the source and leaves an empty file for every kernel header the source includes.
// What matters to a stall passes through hostTouch(): each is a place where the thermal thread can stop.
#pragma once
#ifdef __aarch64__
#include <arm_acle.h>
#else
#define __builtin_arm_dsb(domain) __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>
#define KERNEL 1

// ---- the world's side (thermal_stall.cpp)
void hostTouch(const char *what, uint64_t ns);   // the running context uses this much time here
uint64_t hostNow();
void hostWait(uint64_t ns);                      // the thermal thread sleeps
unsigned hostCpu();
uint64_t hostRuntime();                          // the thermal thread's own CPU time
void hostLog(const char *line);
bool hostBootArg(const char *name, uint32_t &value);
void hostHalt(const char *why);
void hostPark();
bool hostSensor(uintptr_t va);                    // a TSENS register
void hostFcWrite(const volatile uint32_t *word);
void hostHold(bool on);                           // the watch's mark that it holds a cluster is about to change
void hostTry();                                   // before a lock is tried
void hostUnpause();                               // the lock wanted belongs to a callback that stands still: it goes on now
bool hostIsThread();                              // the thermal thread runs, not a callback or a thread call
uint64_t hostGpuLoad();
void hostSignal(unsigned cpu);
extern int hostSpin;                             // spin locks held by whoever runs

// ---- types
using SInt32 = int32_t;
using UInt32 = uint32_t;
using IOReturn = int;
using IOOptionBits = uint32_t;
using IOInterruptState = uint64_t;
using boolean_t = int;
using wait_result_t = int;
using kern_return_t = int;
using processor_t = void *;
using host_t = void *;
using thread_t = void *;
using mach_msg_type_number_t = unsigned;
#define FALSE 0
#define TRUE 1
constexpr int KERN_SUCCESS = 0;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnUnsupported = 1, kIOReturnBadArgument = 2, kIOReturnNoMemory = 3, kIOReturnNotReady = 4,
                   kIOReturnBusy = 5;
constexpr uint32_t kIOMessageServicePropertyChange = 1, kIOMessageSystemWillPowerOff = 2, kIOMessageSystemWillRestart = 3;
constexpr unsigned kIOMapAnywhere = 1, kIOMapInhibitCache = 2, kIOMapReadOnly = 4, kIODirectionInOut = 3, kMillisecondScale = 1000000;
constexpr int THREAD_UNINT = 0, THREAD_TIMED_OUT = 1;
constexpr thread_t THREAD_NULL = nullptr;
#define PROCESSOR_NULL nullptr
#define THREAD_CONTINUE_NULL nullptr

// ---- time, log, arguments
inline uint64_t mach_absolute_time() { hostTouch("clock", 100); return hostNow(); }
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
inline void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *t) { *t = hostNow() + uint64_t(n) * scale; }
inline void IODelay(unsigned us) { hostTouch("delay", us * 1000ull); }
inline void IOSleep(unsigned ms) { hostWait(ms * 1000000ull); }
void IOLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
inline void IOLog(const char *fmt, ...)
{
  char line[4096];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  hostTouch("log", 5000);
  hostLog(line);
}
inline bool PE_parse_boot_argn(const char *name, void *value, size_t)
{
  uint32_t v;
  if (!hostBootArg(name, v)) return false;
  std::memcpy(value, &v, sizeof v);
  return true;
}
inline bool PE_parse_boot_arg_str(const char *, char *, size_t) { return false; }

// ---- memory and locks
inline void *IOMallocData(size_t n) { return std::calloc(1, n); }
inline void IOFreeData(void *p, size_t) { std::free(p); }
struct IOLock { bool held = false; };
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockLock(IOLock *l)
{
  hostTouch("mutex", 100);
  if (l->held) { std::printf("a mutex taken twice\n"); std::abort(); }
  l->held = true;
}
inline void IOLockUnlock(IOLock *l) { l->held = false; hostTouch("mutex", 100); }
inline void IOLockWakeup(IOLock *, void *, bool) {}
inline int IOLockSleep(IOLock *, void *, int) { std::printf("the thread parked\n"); std::abort(); }
inline int IOLockSleepDeadline(IOLock *, void *, uint64_t, int) { return THREAD_TIMED_OUT; }
struct IOSimpleLock { bool held = false; };
inline IOSimpleLock *IOSimpleLockAlloc() { return new IOSimpleLock; }
inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
inline bool IOSimpleLockTryLock(IOSimpleLock *l)
{
  hostTry();
  if (l->held) return false;
  ++hostSpin;
  return l->held = true;
}
inline void IOSimpleLockUnlock(IOSimpleLock *l) { l->held = false; --hostSpin; }
inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l)
{
  hostTouch("spin lock", 50);
  if (l->held) hostUnpause();
  if (!IOSimpleLockTryLock(l)) { std::printf("a spin lock taken twice\n"); std::abort(); }
  return 0;
}
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) { IOSimpleLockUnlock(l); hostTouch("spin lock", 50); }

// ---- objects
struct OSObject {
  virtual ~OSObject() = default;
  int refs = 1;
  void retain() { ++refs; }
  void release() { if (--refs == 0) delete this; }
};
#define OSDynamicCast(type, object) (dynamic_cast<type *>(object))
#define OSSafeReleaseNULL(object) do { if (object) (object)->release(); (object) = nullptr; } while (0)
struct OSBoolean : OSObject {
  bool v;
  explicit OSBoolean(bool b) : v(b) {}
  bool isTrue() const { return v; }
};
struct OSNumber : OSObject {
  uint64_t v;
  explicit OSNumber(uint64_t n) : v(n) {}
  static OSNumber *withNumber(uint64_t n, unsigned) { return new OSNumber(n); }
  uint64_t unsigned64BitValue() const { return v; }
  uint32_t unsigned32BitValue() const { return uint32_t(v); }
  unsigned numberOfBits() const { return 32; }
};
struct OSString : OSObject {
  std::string s;
  bool isEqualTo(const char *t) const { return s == t; }
};
struct OSSymbol : OSString {
  static const OSSymbol *withCStringNoCopy(const char *name) { auto *key = new OSSymbol; key->s = name; return key; }
  void release() const { const_cast<OSSymbol *>(this)->OSObject::release(); }
};
struct OSData : OSObject {
  static OSData *withBytes(const void *, size_t) { return new OSData; }
};
struct OSDictionary : OSObject {
  std::map<std::string, OSObject *> items;
  std::string service;
  static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
  ~OSDictionary() override { for (auto &i : items) i.second->release(); }
  bool setObject(const char *k, OSObject *o)
  {
    o->retain();
    if (auto *&was = items[k]) was->release(), was = o;
    else was = o;
    return true;
  }
  OSObject *getObject(const char *k) const { const auto i = items.find(k); return i == items.end() ? nullptr : i->second; }
};
#include "pressure_root.h"
struct IOPMPowerState {};
struct IOService : OSObject {
  static IOPMrootDomain *getPMRootDomain() { return pressureRoot(); }
  std::string name;
  static std::map<std::string, IOService *> &all() { static std::map<std::string, IOService *> m; return m; }
  static OSDictionary *serviceMatching(const char *n) { auto *d = new OSDictionary; d->service = n; return d; }
  static IOService *copyMatchingService(OSDictionary *m)
  {
    hostTouch("registry", 2000);
    const auto i = all().find(m->service);
    if (i == all().end()) return nullptr;
    i->second->retain();
    return i->second;
  }
  virtual OSObject *property(const char *) { return nullptr; }
  OSObject *copyProperty(const char *k) { hostTouch("registry", 1000); return property(k); }
  void setProperty(const char *, OSObject *) { hostTouch("registry", 1000); }
  void setProperty(const char *, const char *) { hostTouch("registry", 1000); }
  bool setProperty(const char *key, uint64_t n, unsigned)
  {
    hostTouch("registry", 1000);
    if (pressureRecord) pressureProperties[key] = unsigned(n);
    return true;
  }
  bool setProperty(const char *key, bool b) { return setProperty(key, uint64_t(b), 1); }
  void removeProperty(const char *key) { if (pressureRecord) pressureProperties.erase(key); }
  void messageClients(uint32_t, void *arg)
  {
    hostTouch("registry", 1000);
    if (pressureRecord && !std::strcmp(static_cast<char *>(arg), "thermal-state"))
      pressureEvents.push_back(pressureProperties.count("thermal-state") ? int(pressureProperties.at("thermal-state")) : -1);
  }
  bool isInactive() const { return false; }
  void registerService() {}
  IOService *getProvider() { return nullptr; }
  virtual IOService *probe(IOService *, SInt32 *) { return this; }
  virtual bool start(IOService *) { return true; }
  virtual void stop(IOService *) {}
  virtual void free() {}
  virtual void systemWillShutdown(IOOptionBits) {}
  virtual IOReturn setPowerState(unsigned long, IOService *) { return 0; }
  virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
  IOReturn callPlatformFunction(const char *key, bool, void *first, void *, void *, void *)
  {
    hostTouch("registry", 2000);
    if (pressureRecord && !std::strcmp(key, "piano-gpu-power-state")) gpuReported = uint32_t(uintptr_t(first));
    return kIOReturnSuccess;
  }
};
struct IOPlatformExpertDevice : IOService {};
#define OSDeclareDefaultStructors(name) public:
#define OSDefineMetaClassAndStructors(name, super)

// ---- registers: 64 KiB of physical addresses are a block of the host's memory
inline uintptr_t hostPage(uint64_t pa)
{
  static std::map<uint64_t, uint32_t *> pages;
  uint32_t *&p = pages[pa >> 16];
  if (!p) p = static_cast<uint32_t *>(std::calloc(1, 65536));
  return reinterpret_cast<uintptr_t>(p) + (pa & 65535);
}
struct IOMemoryMap : OSObject {
  uint64_t pa = 0;
  uintptr_t getVirtualAddress() const { return hostPage(pa); }
};
struct IOMemoryDescriptor : OSObject {
  uint64_t pa = 0;
  static IOMemoryDescriptor *withPhysicalAddress(uint64_t at, uint64_t, int) { auto *d = new IOMemoryDescriptor; d->pa = at; return d; }
  IOMemoryMap *map(unsigned options)
  {
    if (pa >> 16 == 0x1643 && (pa != 0x16430000 || !(options & kIOMapReadOnly))) { std::printf("the receive half is mapped for writing, or past its first page\n"); std::abort(); }
    auto *m = new IOMemoryMap;
    m->pa = pa;
    return m;
  }
};
struct IODeviceMemory : IOMemoryDescriptor {
  static IODeviceMemory *withRange(uint64_t at, uint64_t) { auto *d = new IODeviceMemory; d->pa = at; return d; }
};

// ---- processors and threads
struct ml_topology_cpu { unsigned cpu_id; uint32_t phys_id; };
struct ml_topology_info_t { unsigned num_cpus; ml_topology_cpu cpus[8]; };
inline const ml_topology_info_t *ml_get_topology_info()
{
  static const ml_topology_info_t t = {8, {{0, 0}, {1, 0x100}, {2, 0x200}, {3, 0x300}, {4, 0x400}, {5, 0x500}, {6, 0x10000}, {7, 0x10100}}};
  return &t;
}
inline unsigned hostProcessors[8];
inline int cpu_number() { return int(hostCpu()); }
constexpr int PROCESSOR_BASIC_INFO = 1, PROCESSOR_CPU_LOAD_INFO = 2, PROCESSOR_BASIC_INFO_COUNT = 1, PROCESSOR_CPU_LOAD_INFO_COUNT = 4;
constexpr int CPU_STATE_USER = 0, CPU_STATE_SYSTEM = 1, CPU_STATE_NICE = 3;
struct processor_basic_info_data_t { int running; };
struct processor_cpu_load_info_data_t { unsigned cpu_ticks[4]; };
using processor_info_t = int *;
using processor_flavor_t = int;
uint64_t hostActive(unsigned cpu);
inline boolean_t ml_set_interrupts_enabled(boolean_t) { return TRUE; }
inline thread_t current_thread() { return hostIsThread() ? static_cast<void *>(&hostSpin) : &hostProcessors[0]; }
inline int thread_block(void *) { return 0; }
inline void thread_deallocate(thread_t) {}
inline void thread_set_thread_name(thread_t, const char *) {}
inline int kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *) { return KERN_SUCCESS; }

// ---- thread calls: queued here, run by the world in a thread of their own
struct thread_call { void (*func)(void *, void *); void *arg; bool pending = false; };
using thread_call_t = thread_call *;
using thread_call_param_t = void *;
constexpr int THREAD_CALL_PRIORITY_HIGH = 0, THREAD_CALL_OPTIONS_ONCE = 1;
inline std::vector<thread_call_t> hostCalls;
inline std::map<thread_call_t, uint64_t> hostDelayedCalls;
inline thread_call_t thread_call_allocate_with_options(void (*f)(void *, void *), void *arg, int, int) { return new thread_call{f, arg}; }
inline boolean_t thread_call_enter(thread_call_t c)
{
  if (hostSpin) { std::printf("a thread call entered under a spin lock\n"); std::abort(); }
  hostDelayedCalls.erase(c);
  const bool was = c->pending;
  if (!was) hostCalls.push_back(c);
  c->pending = true;
  return was;
}
inline boolean_t thread_call_enter_delayed(thread_call_t c, uint64_t deadline)
{
  if (hostSpin) { std::printf("a thread call entered under a spin lock\n"); std::abort(); }
  const bool was = c->pending || hostDelayedCalls.count(c) != 0;
  hostDelayedCalls[c] = deadline;
  return was;
}
inline boolean_t thread_call_cancel(thread_call_t c)
{
  const bool was = c->pending || hostDelayedCalls.erase(c) != 0;
  std::erase(hostCalls, c);
  c->pending = false;
  return was;
}
inline boolean_t thread_call_cancel_wait(thread_call_t c) { return thread_call_cancel(c); }
inline boolean_t thread_call_free(thread_call_t c) { hostDelayedCalls.erase(c); delete c; return true; }

// ---- the scheduler's callbacks
constexpr unsigned PERFCONTROL_CLASS_IDLE = 1, PERFCONTROL_CLASS_BACKGROUND = 4, PERFCONTROL_CLASS_UTILITY = 5;
constexpr unsigned SCHED_PERFCONTROL_CALLBACKS_VERSION_5 = 5;
enum perfcontrol_event { CONTEXT_SWITCH, QUANTUM_EXPIRY };
struct perfcontrol_thread_data { unsigned perfctl_class; void *perfctl_state; uint64_t scheduling_latency_at_same_basepri = 0; };
struct perfcontrol_cpu_counters {};
struct sched_perfcontrol_callbacks {
  unsigned version;
  void (*csw)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, perfcontrol_thread_data *, perfcontrol_cpu_counters *,
              uint64_t *);
  void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, uint64_t *);
};
inline sched_perfcontrol_callbacks *hostSched;
inline void sched_perfcontrol_register_callbacks(sched_perfcontrol_callbacks *c, unsigned) { hostSched = c; }
inline void sched_perfcontrol_inherit_recommendation_from_tg(unsigned, bool) {}
inline void cpu_broadcast_xcall_simple(bool, void (*call)(void *), void *arg) { call(arg); }

// ---- sysctl, kauth
struct sysctl_req { void *oldptr; size_t oldlen, oldidx; const void *newptr; size_t newlen; };
struct sysctl_oid_list {};
struct sysctl_oid {
  sysctl_oid_list *oid_parent;
  int oid_number, oid_kind;
  const char *oid_name;
  int (*oid_handler)(sysctl_oid *, void *, int, sysctl_req *);
  int oid_arg2;
  const char *oid_fmt, *oid_descr;
  int oid_version;
};
#define SYSCTL_DECL(name)
inline sysctl_oid_list sysctl__machdep_children;
inline std::map<std::string, sysctl_oid *> hostSysctls;
inline void sysctl_register_oid(sysctl_oid *o) { hostSysctls[o->oid_name] = o; }
constexpr unsigned CTLTYPE_INT = 2, CTLTYPE_STRING = 3, CTLFLAG_RD = 0x80000000, CTLFLAG_RW = 0xc0000000, CTLFLAG_ANYBODY = 0x10000000,
                   CTLFLAG_LOCKED = 0x800000, CTLFLAG_OID2 = 0x400000;
constexpr int OID_AUTO = -1, SYSCTL_OID_VERSION = 1;
inline int SYSCTL_OUT(sysctl_req *r, const void *p, size_t n)
{
  if (!r->oldptr) { r->oldidx = n; return 0; }
  if (n > r->oldlen) return ENOMEM;
  std::memcpy(r->oldptr, p, n);
  r->oldidx = n;
  return 0;
}
inline int SYSCTL_IN(sysctl_req *r, void *p, size_t n) { std::memcpy(p, r->newptr, n); return 0; }
inline int sysctl_handle_int(sysctl_oid *, int *v, int, sysctl_req *r)
{
  const int e = SYSCTL_OUT(r, v, sizeof *v);
  if (!e && r->newptr) std::memcpy(v, r->newptr, sizeof *v);
  return e;
}
using kauth_cred_t = void *;
using kauth_action_t = int;
using kauth_listener_t = void *;
constexpr int KAUTH_FILEOP_EXEC = 1, KAUTH_RESULT_DEFER = 0;
#define KAUTH_SCOPE_FILEOP "fileop"
inline kauth_cred_t kauth_cred_get() { return nullptr; }
inline bool kauth_cred_issuser(kauth_cred_t) { return true; }
inline kauth_listener_t kauth_listen_scope(const char *, int (*)(kauth_cred_t, void *, kauth_action_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t),
                                           void *) { return nullptr; }

// ---- the other kexts
extern "C" {
inline int hz = 100;
inline uint64_t thread_get_runtime_self() { hostTouch("runtime", 100); return hostRuntime(); }
inline volatile uint32_t armcpu_core_sgi[8], armcpu_core_timer[8];
uint64_t armcpu_spi_count(uint32_t intid);
inline void *cpu_datap(int cpu) { return &hostProcessors[cpu]; }
inline kern_return_t cpu_signal(void *cpu, uint32_t signal, void *, void *)
{
  if (signal) { std::printf("a signal that is not a nop\n"); std::abort(); }
  hostSignal(unsigned(static_cast<unsigned *>(cpu) - hostProcessors));
  return KERN_SUCCESS;
}
inline int32_t adreno830_thermal_state(uint32_t *flags) { *flags = 0; return 0; }
inline void adreno830_dcvs_park() { hostPark(); }
inline uint64_t adreno830_dcvs_load() { return hostGpuLoad(); }
inline int piano_thermal_halt(char *why) { hostHalt(why); return 0; }
inline bool piano_log_verbose() { return false; }
inline processor_t cpu_to_processor(int cpu) { return &hostProcessors[cpu]; }
inline processor_t thread_bind(processor_t) { return nullptr; }
inline kern_return_t processor_info(processor_t p, processor_flavor_t what, host_t *, processor_info_t out, mach_msg_type_number_t *)
{
  hostTouch("processor", 200);
  const unsigned cpu = unsigned(static_cast<unsigned *>(p) - hostProcessors);
  if (what == PROCESSOR_BASIC_INFO) *out = 1;
  else *reinterpret_cast<processor_cpu_load_info_data_t *>(out) = {{unsigned(hostActive(cpu) / 10000000), 0, 0, 0}};
  return KERN_SUCCESS;
}
}
