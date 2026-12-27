// SPDX-License-Identifier: GPL-2.0-or-later
// A stand-in for the kernel PianoUsbHost.cpp is built against, so that the port's replay links the driver itself: threads that run one at
// a time on a clock of their own (every run is the same run), the locks and waits with their rules checked, and as much of libkern and
// IOKit as the driver uses. The kernel headers the driver names are empty files made by ../run-port-replay-host.sh.
#pragma once
#include <algorithm>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#define KERNEL 1

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: at %.3f s in %s: %s\n", __FILE__, __LINE__, double(sim::us) / 1e6, \
                                               sim::self->name.c_str(), #c); std::abort(); } } while (0)

// ------------------------------------------------------------------------------------------------------------------- threads and time
namespace sim {
constexpr uint64_t kNever = ~0ull;
struct Thread {
  std::string name = "?";
  std::condition_variable cv;
  const void *event = nullptr;   // what it waits for
  uint64_t deadline = kNever, order = 0;
  bool ready = true, timedOut = false;
  int spinlocks = 0;
};
inline std::mutex baton;
inline std::vector<Thread *> threads;
inline uint64_t us = 1000000, orders;
inline thread_local Thread *self;
inline Thread *running;
inline std::function<void()> interrupts = [] {};   // delivers what is pending; called where the kernel could take one
inline bool inInterrupt, masked;

inline void makeReady(Thread *t, bool timedOut)
{
  t->ready = true;
  t->timedOut = timedOut;
  t->event = nullptr;
  t->deadline = kNever;
  t->order = ++orders;
}
inline void expire()
{
  for (;;) {
    Thread *due = nullptr;
    for (Thread *t : threads)
      if (!t->ready && t->deadline <= us && (!due || t->deadline < due->deadline)) due = t;
    if (!due) return;
    makeReady(due, true);
  }
}
inline Thread *pick()
{
  for (;;) {
    expire();
    Thread *next = nullptr;
    for (Thread *t : threads)
      if (t->ready && (!next || t->order < next->order)) next = t;
    if (next) return next;
    uint64_t soonest = kNever;
    for (Thread *t : threads) soonest = std::min(soonest, t->deadline);
    if (soonest == kNever) {
      std::fprintf(stderr, "every thread waits for ever\n");
      std::abort();
    }
    us = soonest;
  }
}
// The calling thread gives the processor away; it comes back when it is ready and its turn.
inline void yield()
{
  CHECK(!inInterrupt && !self->spinlocks && !masked);
  std::unique_lock<std::mutex> hold(baton);
  running = pick();
  running->cv.notify_one();
  self->cv.wait(hold, [] { return running == self; });
}
inline void waitOn(const void *event, uint64_t deadline)
{
  self->event = event;
  self->deadline = deadline;
  self->ready = false;
}
inline void wake(const void *event)
{
  for (Thread *t : threads)
    if (!t->ready && t->event == event) makeReady(t, false);
}
inline void sleepUs(uint64_t length)
{
  interrupts();
  waitOn(nullptr, us + length);
  yield();
  interrupts();
}
template <class Done> bool until(Done done, uint64_t ms)
{
  const uint64_t end = us + ms * 1000;
  while (!done()) {
    if (us >= end) return false;
    sleepUs(1000);
  }
  return true;
}
inline void spawn(const char *name, std::function<void()> body)
{
  auto *t = new Thread;
  t->name = name;
  t->order = ++orders;
  threads.push_back(t);
  std::thread([t, body] {
    self = t;
    {
      std::unique_lock<std::mutex> hold(baton);
      t->cv.wait(hold, [t] { return running == t; });
    }
    body();
    std::unique_lock<std::mutex> hold(baton);
    threads.erase(std::find(threads.begin(), threads.end(), t));
    running = pick();
    running->cv.notify_one();
  }).detach();
}
inline void boot()
{
  self = running = new Thread;
  self->name = "test";
  threads.push_back(self);
}
}  // namespace sim

typedef int kern_return_t, IOReturn, OSReturn, boolean_t, wait_result_t;
typedef int32_t SInt32;
typedef uint32_t UInt32, IOOptionBits;
typedef unsigned long vm_size_t;
typedef void *event_t;
#define thread_t SimThread
typedef sim::Thread *thread_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
#undef FALSE
#undef TRUE
enum { FALSE = 0, TRUE = 1 };
enum : int { KERN_SUCCESS = 0, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1, THREAD_UNINT = 0, TIMEOUT_URGENCY_SYS_NORMAL = 0, TIMEOUT_URGENCY_LEEWAY = 1 };
constexpr uint32_t kSecondScale = 1000000000;
#ifndef NSEC_PER_MSEC
#define NSEC_PER_MSEC 1000000ull
#endif
#define THREAD_CONTINUE_NULL nullptr

inline uint64_t mach_absolute_time() { return sim::us * 1000; }
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }
inline thread_t current_thread() { return sim::self; }
inline void thread_set_thread_name(thread_t t, const char *name) { t->name = name; }
inline void thread_deallocate(thread_t) {}
inline kern_return_t kernel_thread_start(thread_continue_t f, void *arg, thread_t *out)
{
  sim::spawn("kernel thread", [f, arg] { f(arg, 0); });
  *out = sim::threads.back();
  return KERN_SUCCESS;
}
inline void assert_wait(event_t e, int) { sim::waitOn(e, sim::kNever); }
inline void assert_wait_timeout_with_leeway(event_t e, int, int, uint32_t ms, uint32_t, uint64_t) { sim::waitOn(e, sim::us + uint64_t(ms) * 1000); }
inline void clear_wait(thread_t t, int) { sim::makeReady(t, false); }
inline wait_result_t thread_block(void *)
{
  sim::yield();
  sim::interrupts();
  return sim::self->timedOut ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
inline void thread_wakeup_prim(event_t e, boolean_t, int) { sim::wake(e); }
inline void thread_wakeup(event_t e) { sim::wake(e); }
inline boolean_t ml_set_interrupts_enabled(boolean_t on)
{
  const bool was = !sim::masked;
  sim::masked = !on;
  if (on) sim::interrupts();
  return was;
}

inline void IODelay(unsigned us) { sim::us += us; }
inline void IOSleep(unsigned ms) { sim::sleepUs(uint64_t(ms) * 1000); }
inline std::vector<std::string> gLog;   // the driver's lines
inline void IOLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
inline void IOLog(const char *fmt, ...)
{
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  CHECK(n >= 0 && n <= 255);   // what IOLog keeps of one line
  gLog.push_back(line);
  if (getenv("REPLAY_LOG")) std::printf("%10.3f %s", double(sim::us) / 1e6, line);
}

struct IOSimpleLock { bool held = false; };
inline IOSimpleLock *IOSimpleLockAlloc() { return new IOSimpleLock; }
inline void IOSimpleLockLock(IOSimpleLock *l)
{
  CHECK(!l->held);
  l->held = true;
  ++sim::self->spinlocks;
}
inline void IOSimpleLockUnlock(IOSimpleLock *l)
{
  CHECK(l->held);
  l->held = false;
  if (!--sim::self->spinlocks) sim::interrupts();
}
inline boolean_t IOSimpleLockLockDisableInterrupt(IOSimpleLock *l)
{
  const bool was = !sim::masked;
  sim::masked = true;
  IOSimpleLockLock(l);
  return was;
}
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, boolean_t was)
{
  sim::masked = !was;
  IOSimpleLockUnlock(l);
}
struct IOLock { sim::Thread *owner = nullptr; };
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockLock(IOLock *l)
{
  CHECK(!sim::inInterrupt && !sim::self->spinlocks && l->owner != sim::self);
  while (l->owner) {
    sim::waitOn(l, sim::kNever);
    sim::yield();
  }
  l->owner = sim::self;
}
inline void IOLockUnlock(IOLock *l)
{
  CHECK(l->owner == sim::self);
  l->owner = nullptr;
  sim::wake(l);
}

// ------------------------------------------------------------------------------------------------------------------------- libkern
class OSObject;
class OSSymbol;
struct OSMetaClass {
  const char *name;
  const OSMetaClass *super;
  static std::map<std::string, const OSMetaClass *> &all()
  {
    static std::map<std::string, const OSMetaClass *> classes;
    return classes;
  }
  OSMetaClass(const char *n, const OSMetaClass *s) : name(n), super(s) { all()[n] = this; }
  const char *getClassName() const { return name; }
  static const OSMetaClass *getMetaClassWithName(const OSSymbol *name);
};
#define OSDeclareDefaultStructors(cls) \
 public: \
  static const OSMetaClass metaClass; \
  const OSMetaClass *getMetaClass() const override { return &metaClass; }
#define OSDefineMetaClassAndStructors(cls, base) const OSMetaClass cls::metaClass(#cls, &base::metaClass);
#define SIM_CLASS(cls, base) \
 public: \
  static inline const OSMetaClass metaClass{#cls, &base::metaClass}; \
  const OSMetaClass *getMetaClass() const override { return &metaClass; }

class OSObject {
 public:
  static inline const OSMetaClass metaClass{"OSObject", nullptr};
  virtual const OSMetaClass *getMetaClass() const { return &metaClass; }
  virtual ~OSObject() { refs = -1; }
  virtual bool init() { return true; }
  void retain() { ++refs; }
  void release()
  {
    CHECK(refs > 0);
    if (!--refs) delete this;
  }
  bool isA(const char *name) const
  {
    for (const OSMetaClass *m = getMetaClass(); m; m = m->super)
      if (!strcmp(m->name, name)) return true;
    return false;
  }
  int refs = 1;
};
#define OSDynamicCast(type, object) (dynamic_cast<type *>(object))
#define OSTypeAlloc(type) (new type)
#define OSSafeReleaseNULL(object) do { if (object) (object)->release(); (object) = nullptr; } while (0)

class OSString : public OSObject {
  SIM_CLASS(OSString, OSObject)
  std::string text;
  bool isEqualTo(const char *s) const { return text == s; }
  const char *getCStringNoCopy() const { return text.c_str(); }
};
class OSSymbol : public OSString {
  SIM_CLASS(OSSymbol, OSString)
  static const OSSymbol *withCString(const char *s)
  {
    auto *symbol = new OSSymbol;
    symbol->text = s;
    return symbol;
  }
  void release() const { const_cast<OSSymbol *>(this)->OSObject::release(); }
};
inline const OSMetaClass *OSMetaClass::getMetaClassWithName(const OSSymbol *name)
{
  const auto it = all().find(name->text);
  return it == all().end() ? nullptr : it->second;
}
class OSNumber : public OSObject {
  SIM_CLASS(OSNumber, OSObject)
  uint64_t value = 0;
  uint32_t unsigned32BitValue() const { return uint32_t(value); }
};
class OSBoolean : public OSObject {
  SIM_CLASS(OSBoolean, OSObject)
  bool value = false;
  bool isTrue() const { return value; }
};
class OSData : public OSObject {
  SIM_CLASS(OSData, OSObject)
  std::vector<uint64_t> bytes;
  unsigned length = 0;
  static OSData *withBytes(const void *b, unsigned n)
  {
    auto *d = new OSData;
    d->bytes.resize(n / 8 + 1);
    d->length = n;
    memcpy(d->bytes.data(), b, n);
    return d;
  }
  unsigned getLength() const { return length; }
  const void *getBytesNoCopy() const { return bytes.data(); }
};
class OSArray : public OSObject {
  SIM_CLASS(OSArray, OSObject)
  static OSArray *withObjects(const OSObject **, unsigned) { return new OSArray; }
};
class OSDictionary : public OSObject {
  SIM_CLASS(OSDictionary, OSObject)
  std::string matching;
};
class OSIterator : public OSObject {
  SIM_CLASS(OSIterator, OSObject)
  std::vector<OSObject *> items;
  size_t at = 0;
  OSObject *getNextObject() { return at < items.size() ? items[at++] : nullptr; }
  ~OSIterator() override
  {
    for (OSObject *o : items) o->release();
  }
};
inline OSReturn OSKextLoadKextWithIdentifier(const char *) { return 0; }

// --------------------------------------------------------------------------------------------------------------------------- IOKit
enum : IOReturn { kIOReturnSuccess = 0, kIOReturnError = -1, kIOReturnNoMemory = -2, kIOReturnNoResources = -3, kIOReturnUnsupported = -4,
                  kIOReturnNotReady = -5, kIOReturnBusy = -6, kIOReturnNoInterrupt = -7, kIOReturnExclusiveAccess = -8, kIOPMAckImplied = 0 };
enum : uint32_t { kIOInterruptTypeLevel = 1, kIOMapAnywhere = 1, kIOMapInhibitCache = 2, kIOServiceSynchronous = 2,
                  kIOMessageSystemWillRestart = 1, kIOMessageSystemWillPowerOff = 2, kIOMessageServicePropertyChange = 3,
                  kIOPMPowerStateVersion1 = 1, kIOPMPowerOn = 2, kIOPMDeviceUsable = 0x8000 };
typedef unsigned long IOPMPowerFlags;
struct IOPMPowerState { unsigned long words[12]; };
struct IORegistryPlane {};
inline IORegistryPlane *gIOServicePlane = new IORegistryPlane, *gIOPowerPlane = new IORegistryPlane;
enum IOMatch { gIOPublishNotification, gIOGeneralInterest };

constexpr uint64_t kMapped = 1ull << 40;   // where the board's physical addresses are mapped
class IOMemoryMap : public OSObject {
  SIM_CLASS(IOMemoryMap, OSObject)
  uint64_t pa = 0;
  uint64_t getVirtualAddress() const { return pa + kMapped; }
};
class IODeviceMemory : public OSObject {
  SIM_CLASS(IODeviceMemory, OSObject)
  uint64_t pa = 0;
  static IODeviceMemory *withRange(uint64_t base, uint64_t)
  {
    auto *m = new IODeviceMemory;
    m->pa = base;
    return m;
  }
  IOMemoryMap *map(unsigned)
  {
    auto *m = new IOMemoryMap;
    m->pa = pa;
    return m;
  }
};

class IORegistryEntry : public OSObject {
  SIM_CLASS(IORegistryEntry, OSObject)
  std::string name = "?";
  std::map<std::string, OSObject *> properties;
  std::map<IORegistryPlane *, IORegistryEntry *> parents;
  ~IORegistryEntry() override
  {
    for (auto &[key, value] : properties) value->release();
  }
  void setName(const char *n) { name = n; }
  const char *getName() const { return name.c_str(); }
  IORegistryEntry *getParentEntry(IORegistryPlane *plane)
  {
    const auto it = parents.find(plane);
    return it == parents.end() ? nullptr : it->second;
  }
  void setProperty(const char *key, OSObject *value)
  {
    value->retain();
    if (OSObject *&slot = properties[key]) slot->release();
    properties[key] = value;
  }
  void setProperty(const char *key, const char *value)
  {
    auto *s = new OSString;
    s->text = value;
    setProperty(key, s);
    s->release();
  }
  void setProperty(const char *key, uint64_t value, unsigned)
  {
    auto *n = new OSNumber;
    n->value = value;
    setProperty(key, n);
    n->release();
  }
  OSObject *getProperty(const char *key)
  {
    const auto it = properties.find(key);
    return it == properties.end() ? nullptr : it->second;
  }
  const char *text(const char *key)
  {
    auto *s = OSDynamicCast(OSString, getProperty(key));
    return s ? s->getCStringNoCopy() : "";
  }
};

class IOService;
class IONotifier;
typedef bool (*IOServiceMatchingNotificationHandler)(void *, void *, IOService *, IONotifier *);
typedef void (*IOInterruptAction)(OSObject *, void *, IOService *, int);
typedef IOReturn (*IOServiceInterestHandler)(void *, void *, UInt32, IOService *, void *, size_t);
class IOPlatformExpert;

class IOService : public IORegistryEntry {
  SIM_CLASS(IOService, IORegistryEntry)
  static inline std::vector<IOService *> published;       // registered, and not terminated
  static inline std::vector<IONotifier *> notifiers;
  IOService *provider = nullptr;
  std::vector<IOService *> clients, powerChildren;
  unsigned long powerState = 0;
  bool acknowledged = false;

  virtual IOService *probe(IOService *, SInt32 *) { return this; }
  virtual bool start(IOService *p) { return attach(p); }
  virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
  virtual IOReturn getInterruptType(int, int *) { return kIOReturnNoInterrupt; }
  virtual IOReturn registerInterrupt(int, OSObject *, IOInterruptAction, void *) { return kIOReturnNoInterrupt; }
  virtual IOReturn unregisterInterrupt(int) { return kIOReturnNoInterrupt; }
  virtual IOReturn enableInterrupt(int) { return kIOReturnNoInterrupt; }
  virtual IOReturn disableInterrupt(int) { return kIOReturnNoInterrupt; }
  virtual IOReturn callPlatformFunction(const char *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
  virtual void stop(IOService *) {}
  virtual void providerPublished() {}   // the stand-in's matching: a published service starts what the test put on its class

  bool attach(IOService *p)
  {
    provider = p;
    parents[gIOServicePlane] = p;
    p->clients.push_back(this);
    return true;
  }
  void detach()
  {
    if (!provider) return;
    auto &c = provider->clients;
    c.erase(std::remove(c.begin(), c.end(), this), c.end());
    provider = nullptr;
    parents.erase(gIOServicePlane);
  }
  IOService *getProvider() const { return provider; }
  void setDeviceMemory(OSArray *) {}
  void registerService(unsigned = 0);
  bool terminate(unsigned)
  {
    published.erase(std::remove(published.begin(), published.end(), this), published.end());
    while (!clients.empty()) {
      IOService *c = clients.back();
      c->stop(this);
      c->terminate(0);
      c->detach();
      c->release();
    }
    if (provider && isA("PianoUsbHostNub")) detach();
    return true;
  }
  OSIterator *getClientIterator()
  {
    auto *it = new OSIterator;
    for (IOService *c : clients) {
      c->retain();
      it->items.push_back(c);
    }
    return it;
  }
  // power
  void PMinit() {}
  void PMstop() { parents.erase(gIOPowerPlane); }
  void PMRegisterDevice(IOService *, IOService *) {}
  IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { return kIOReturnSuccess; }
  IOReturn addPowerChild(IOService *c)
  {
    c->parents[gIOPowerPlane] = this;
    powerChildren.push_back(c);
    return kIOReturnSuccess;
  }
  IOReturn changePowerStateTo(unsigned long s) { return powerState = s, kIOReturnSuccess; }
  IOReturn changePowerStateToPriv(unsigned long s) { return powerState = s, kIOReturnSuccess; }
  int getPowerState() const { return int(powerState); }
  void acknowledgeSetPowerState() { acknowledged = true; }

  static OSDictionary *serviceMatching(const char *cls)
  {
    auto *d = new OSDictionary;
    d->matching = cls;
    return d;
  }
  static OSIterator *getMatchingServices(OSDictionary *match)
  {
    auto *it = new OSIterator;
    for (IOService *s : published)
      if (s->isA(match->matching.c_str())) {
        s->retain();
        it->items.push_back(s);
      }
    return it;
  }
  static IOService *copyMatchingService(OSDictionary *match)
  {
    for (IOService *s : published)
      if (s->isA(match->matching.c_str())) return s->retain(), s;
    return nullptr;
  }
  static IOService *waitForMatchingService(OSDictionary *match, uint64_t ns)
  {
    IOService *found = nullptr;
    sim::until([&] { return (found = copyMatchingService(match)) != nullptr; }, ns / 1000000);
    return found;
  }
  static IONotifier *addMatchingNotification(IOMatch, OSDictionary *match, IOServiceMatchingNotificationHandler h, void *target, void *ref = nullptr, int = 0);
  IONotifier *registerInterest(IOMatch, IOServiceInterestHandler, void *, void *) { return nullptr; }
  IONotifier *registerPrioritySleepWakeInterest(IOServiceInterestHandler, void *) { return nullptr; }
  static IOService *getResourceService();
  static void publishResource(const char *key, OSObject *value = nullptr);
  static IOPlatformExpert *getPlatform();
  static IOService *getPMRootDomain() { return nullptr; }
};
class IOPlatformExpert : public IOService { SIM_CLASS(IOPlatformExpert, IOService) };
class IOPlatformExpertDevice : public IOService { SIM_CLASS(IOPlatformExpertDevice, IOService) };
class IONotifier : public OSObject {
  SIM_CLASS(IONotifier, OSObject)
  std::string matching;
  IOServiceMatchingNotificationHandler handler = nullptr;
  void *target = nullptr, *ref = nullptr;
  void remove()
  {
    auto &n = IOService::notifiers;
    n.erase(std::remove(n.begin(), n.end(), this), n.end());
    release();
  }
};
inline IOService *IOService::getResourceService()
{
  static IOService resources;
  return &resources;
}
inline IOPlatformExpert *IOService::getPlatform()
{
  static IOPlatformExpert expert;
  return &expert;
}
inline void IOService::publishResource(const char *key, OSObject *value)
{
  static OSBoolean yes;
  getResourceService()->setProperty(key, value ? value : &yes);
}
inline void IOService::registerService(unsigned)
{
  published.push_back(this);
  for (IONotifier *n : std::vector<IONotifier *>(notifiers))
    if (isA(n->matching.c_str())) n->handler(n->target, n->ref, this, n);
  extern void servicePublished(IOService *);
  servicePublished(this);   // the test's matching
}
inline IONotifier *IOService::addMatchingNotification(IOMatch, OSDictionary *match, IOServiceMatchingNotificationHandler h, void *target, void *ref, int)
{
  auto *n = new IONotifier;
  n->matching = match->matching;
  n->handler = h;
  n->target = target;
  n->ref = ref;
  notifiers.push_back(n);
  for (IOService *s : std::vector<IOService *>(published))
    if (s->isA(n->matching.c_str())) h(target, ref, s, n);
  return n;
}
class IOWorkLoop : public OSObject {
  SIM_CLASS(IOWorkLoop, OSObject)
  IOReturn addEventSource(OSObject *) { return kIOReturnSuccess; }
};
class IOInterruptEventSource : public OSObject {
  SIM_CLASS(IOInterruptEventSource, OSObject)
  typedef void (*Action)(OSObject *, IOInterruptEventSource *, int);
  static IOInterruptEventSource *interruptEventSource(OSObject *, Action, IOService *, int) { return nullptr; }
};

inline std::map<std::string, uint32_t> gBootArgs;
inline boolean_t PE_parse_boot_argn(const char *name, void *out, size_t size)
{
  const auto it = gBootArgs.find(name);
  if (it == gBootArgs.end() || size != 4) return FALSE;
  memcpy(out, &it->second, 4);
  return TRUE;
}
