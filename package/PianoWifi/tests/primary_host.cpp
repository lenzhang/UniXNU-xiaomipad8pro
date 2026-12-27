// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Wi-Fi is the built-in primary en0 from the boot on, whatever came first and whatever configd remembers. The drivers' own
// functions run here: primary_sources.py takes their text out of PianoWifi.cpp, PianoWifiEthernet.cpp, PianoWifi80211.h,
// PianoIfSelfName.h and PianoUnitMac.h, and their matching out of the kext descriptor. IOKit's registration and publication,
// IONetworkInterface's flags and IONetworkStack's units are a model after IONetworkingFamily-188 and xnu-12377, and configd's
// InterfaceNamer one after configd-1405.100.8 ifnamer.c. Every address and network here is made up.
//   python3 primary_sources.py $T/primary.inc && c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include -I$T primary_host.cpp
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <net/if.h>
#include <string>
#include <strings.h>
#include <sys/sysctl.h>
#include <vector>
#include "PianoIfSelfName.h"
#include "PianoUnitMac.h"
#include "PianoWifiNet.h"
#include "WifiApple80211.h"
#include "WifiTxPull.h"
#include "primary-bits.inc"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma clang diagnostic ignored "-Wunused-private-field"

static int failures;
#define CHECK(cond) \
  do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static std::vector<std::string> logLines;
static void logLine(const char *fmt, va_list ap)
{
  char line[600];
  vsnprintf(line, sizeof line, fmt, ap);
  logLines.push_back(line);
}
static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...) { va_list ap; va_start(ap, fmt); logLine(fmt, ap); va_end(ap); }
static void note80211(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note80211(const char *fmt, ...) { va_list ap; va_start(ap, fmt); logLine(fmt, ap); va_end(ap); }

// ------------------------------------------------------------------------------------------------------------ libkern, IOKit
using errno_t = int; using IOReturn = int; using IOOptionBits = uint32_t; using UInt32 = uint32_t; using UInt64 = uint64_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnError = 0x2bc, kIOReturnNoMemory = 0x2bd;
constexpr IOOptionBits kIOServiceSynchronous = 2;
struct OSObject {
  int refs = 1;
  virtual ~OSObject() = default;
  void retain() { ++refs; }
  void release() { if (!--refs) delete this; }
};
#define OSDynamicCast(T, o) (dynamic_cast<T *>(o))
#define OSSafeReleaseNULL(o) do { if (o) { (o)->release(); (o) = nullptr; } } while (0)
struct OSBoolean : OSObject {};
static OSBoolean gTrue, gFalse;
static OSBoolean *const kOSBooleanTrue = &gTrue;
struct OSData : OSObject {
  std::string bytes;
  static OSData *withCapacity(unsigned) { return new OSData; }
  static OSData *withBytes(const void *p, unsigned n) { auto *d = new OSData; d->bytes.assign(static_cast<const char *>(p), n); return d; }
  unsigned getLength() const { return unsigned(bytes.size()); }
  const void *getBytesNoCopy() const { return bytes.data(); }
};
struct OSNumber : OSObject {
  uint64_t value = 0;
  static OSNumber *withNumber(unsigned long long v, unsigned) { auto *n = new OSNumber; n->value = v; return n; }
  uint32_t unsigned32BitValue() const { return uint32_t(value); }
};
struct OSString : OSObject {
  std::string text;
  static OSString *withCString(const char *s) { auto *o = new OSString; o->text = s; return o; }
};
struct OSDictionary : OSObject {
  std::map<std::string, OSObject *> items;
  std::string cls;       // a matching dictionary: the class, or one entry
  uint64_t entry = 0;
  static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
  ~OSDictionary() override { for (auto &i : items) i.second->release(); }
  bool setObject(const char *k, OSObject *o) { o->retain(); if (items.count(k)) items[k]->release(); items[k] = o; return true; }
  OSObject *getObject(const char *k) const { auto i = items.find(k); return i == items.end() ? nullptr : i->second; }
};

static const char kIOPathMatchKey[] = "IOPathMatch", kIOBuiltin[] = "IOBuiltin", kIOPrimaryInterface[] = "IOPrimaryInterface";
static const int planeService = 0, planeTree = 0;
static const int *const gIOServicePlane = &planeService, *const gIODTPlane = &planeTree;
static const int publishNotification = 0;
static const int *const gIOPublishNotification = &publishNotification;

struct IORegistryEntry : OSObject {
  OSDictionary props;
  uint64_t id;
  static uint64_t next;
  IORegistryEntry() : id(++next) {}
  OSObject *getProperty(const char *k) const { return props.getObject(k); }
  OSObject *copyProperty(const char *k) const { OSObject *o = getProperty(k); if (o) o->retain(); return o; }
  bool setProperty(const char *k, OSObject *o) { return props.setObject(k, o); }
  bool setProperty(const char *k, bool b) { return props.setObject(k, b ? &gTrue : &gFalse); }
  bool setProperty(const char *k, const char *s) { OSString *o = OSString::withCString(s); props.setObject(k, o); o->release(); return true; }
  void removeProperty(const char *k) { if (OSObject *o = getProperty(k)) { props.items.erase(k); o->release(); } }
  uint64_t getRegistryEntryID() const { return id; }
  static IORegistryEntry *fromPath(const char *path, const int *plane = nullptr);
};
uint64_t IORegistryEntry::next = 0x100000000ull;
static IORegistryEntry *gChosen;

struct IOService;
struct IONotifier {
  OSDictionary *matching;
  bool (*handler)(void *, void *, IOService *, IONotifier *);
  void *target;
  void remove();
};
struct IOService : IORegistryEntry {
  std::string cls;   // the class chain a match compares: "PianoWifi80211 IO80211Controller"
  std::string name;
  IOService *provider = nullptr;
  std::map<std::string, IOService *> categories;   // the driver matched in each category
  explicit IOService(const char *c) : cls(c), name(cls.substr(0, cls.find(' '))) {}
  bool isA(const std::string &c) const { return (" " + cls + " ").find(" " + c + " ") != std::string::npos; }
  IOService *getProvider() const { return provider; }
  virtual IOReturn setProperties(OSObject *) { return kIOReturnError; }
  std::string path() const { return (provider ? provider->path() + "/" : std::string("IOService:/")) + name; }
  bool getPath(char *out, int *n, const int *) const { *n = snprintf(out, size_t(*n), "%s", path().c_str()) + 1; return true; }
  void registerService(IOOptionBits = 0);
  static OSDictionary *serviceMatching(const char *c) { auto *d = new OSDictionary; d->cls = c; return d; }
  static OSDictionary *registryEntryIDMatching(uint64_t e) { auto *d = new OSDictionary; d->entry = e; return d; }
  static IOService *copyMatchingService(OSDictionary *);
  static IOService *waitForMatchingService(OSDictionary *);
  static IONotifier *addMatchingNotification(const int *, OSDictionary *, bool (*)(void *, void *, IOService *, IONotifier *), void *);
};
struct Blocked {};   // a kernel thread waits for a service: it runs again from its start when something was registered
using wait_result_t = int;
struct Thread { void (*run)(void *, wait_result_t); void *arg; };
using thread_t = Thread *;
#define THREAD_NULL nullptr
constexpr int KERN_SUCCESS = 0;
using thread_call_param_t = void *;
struct Call { void (*run)(void *, void *); void *arg; bool armed; };
using thread_call_t = Call *;

struct World {
  std::vector<IOService *> services;
  std::vector<IONotifier *> notifiers;
  std::vector<Thread> threads;
  std::vector<Call *> calls;
  uint32_t slept = 0;
  bool noThreads = false;
};
static World *w;
static void thread_deallocate(thread_t) {}
static thread_t current_thread() { return nullptr; }
static void thread_terminate(thread_t) {}
static int kernel_thread_start(void (*run)(void *, wait_result_t), void *arg, thread_t *)
{
  if (w->noThreads) return 1;
  w->threads.push_back({run, arg});
  return KERN_SUCCESS;
}
static void IOSleep(uint32_t ms) { w->slept += ms; }
static void *IOMalloc(size_t n) { return ::operator new(n); }
static void IOFree(void *p, size_t) { ::operator delete(p); }
static void PE_parse_boot_argn(const char *, void *, size_t) {}
static void settle()   // every thread and thread call runs until all of them wait
{
  for (bool ran = true; ran;) {
    ran = false;
    std::vector<Thread> threads;
    threads.swap(w->threads);
    for (Thread &t : threads) {
      try { t.run(t.arg, 0); ran = true; } catch (Blocked &) { w->threads.push_back(t); }
    }
    for (Call *c : w->calls)
      if (c->armed) { c->armed = false; c->run(c->arg, nullptr); ran = true; }
  }
}
static bool matches(const OSDictionary *d, const IOService *s) { return d->entry ? s->id == d->entry : s->isA(d->cls); }
void IONotifier::remove() { std::erase(w->notifiers, this); }
IOService *IOService::copyMatchingService(OSDictionary *d)
{
  for (IOService *s : w->services) if (matches(d, s)) { s->retain(); return s; }
  return nullptr;
}
IOService *IOService::waitForMatchingService(OSDictionary *d)
{
  IOService *s = copyMatchingService(d);
  if (!s) throw Blocked{};
  return s;
}
IONotifier *IOService::addMatchingNotification(const int *, OSDictionary *d, bool (*h)(void *, void *, IOService *, IONotifier *), void *t)
{
  d->retain();
  auto *n = new IONotifier{d, h, t};
  w->notifiers.push_back(n);
  const auto services = w->services;
  for (IOService *s : services) if (matches(d, s)) h(t, nullptr, s, n);
  return n;
}
IORegistryEntry *IORegistryEntry::fromPath(const char *path, const int *)
{
  if (!std::strcmp(path, "/chosen")) { if (gChosen) gChosen->retain(); return gChosen; }
  for (IOService *s : w->services) if (s->path() == path) { s->retain(); return s; }
  return nullptr;
}

// ---------------------------------------------------------------------------------------------------- the network interface
struct Ifnet { unsigned unit; std::string lladdr; unsigned flags = 0, index = 0, attaches = 0; };
using ifnet_t = Ifnet *;
static const char *ifnet_name(ifnet_t) { return "en"; }
static unsigned ifnet_unit(ifnet_t i) { return i->unit; }
static unsigned ifnet_flags(ifnet_t i) { return i->flags; }
static unsigned ifnet_type(ifnet_t) { return 6; }
static unsigned ifnet_family(ifnet_t) { return 2; }
static unsigned ifnet_subfamily(ifnet_t) { return 3; }
static unsigned ifnet_index(ifnet_t i) { return i->index; }
static int ifnet_set_flags(ifnet_t i, unsigned v, unsigned mask) { i->flags = (i->flags & ~mask) | (v & mask); return 0; }
static int refuseAddress;
static int ifnet_set_lladdr(ifnet_t i, const void *p, size_t n)
{
  if (refuseAddress) return refuseAddress;
  i->lladdr.assign(static_cast<const char *>(p), n);
  return 0;
}
struct IOEthernetAddress { uint8_t bytes[6]; };
struct IONetworkInterface : IOService {
  ifnet_t ifp = nullptr;
  IONetworkInterface() : IOService("IOEthernetInterface IONetworkInterface") {}
  ifnet_t getIfnet() const { return ifp; }
  // IONetworkInterface::setUnitNumber and isPrimaryInterface: unit 0 of a controller whose provider carries built-in
  bool setUnitNumber(unsigned u)
  {
    if (ifp) return false;
    IOService *nub = provider ? provider->getProvider() : nullptr;
    OSNumber *n = OSNumber::withNumber(u, 32);
    setProperty("IOInterfaceUnit", n);
    n->release();
    setProperty(kIOPrimaryInterface, nub && nub->getProperty("built-in") && u == 0);
    name = "en" + std::to_string(u);
    return true;
  }
};
using IOEthernetInterface = IONetworkInterface;
struct IONetworkMedium : OSObject {
  static IONetworkMedium *medium(unsigned, uint64_t) { return new IONetworkMedium; }
  static bool addMedium(OSDictionary *, IONetworkMedium *) { return true; }
};
using IOMediumType = unsigned;
enum : unsigned { kIOMediumEthernetAuto = 0x20, kIOMediumIEEE80211Auto = 0x80, kIOMediumOptionFullDuplex = 0x100000 };
enum : unsigned { kIONetworkLinkValid = 1, kIONetworkLinkActive = 2 };
struct IOEthernetController : IOService {
  using IOService::IOService;
  unsigned link = 0;
  virtual bool start(IOService *p) { provider = p; return true; }
  virtual void stop(IOService *) {}
  virtual IOReturn getHardwareAddress(IOEthernetAddress *) = 0;
  bool publishMediumDictionary(OSDictionary *) { return true; }
  void setSelectedMedium(IONetworkMedium *) {}
  void setLinkStatus(unsigned s, IONetworkMedium *, uint64_t) { link = s; }
  virtual bool configureInterface(IONetworkInterface *) { return true; }
  bool attachInterface(IONetworkInterface **out, bool)
  {
    auto *n = new IONetworkInterface;
    n->provider = this;
    n->setProperty(kIOBuiltin, provider && provider->getProperty("built-in") != nullptr);   // IONetworkInterface::init
    IOEthernetAddress a;
    getHardwareAddress(&a);
    OSData *mac = OSData::withBytes(a.bytes, 6);
    n->setProperty("IOMACAddress", mac);
    mac->release();
    *out = n;
    return configureInterface(n);
  }
};
static std::string macOf(const IOService *s) { return static_cast<OSData *>(s->getProperty("IOMACAddress"))->bytes; }
static bool yes(const IOService *s, const char *k) { return s->getProperty(k) == kOSBooleanTrue; }

// IONetworkStack: reserveInterfaceUnitNumber (the lowest free unit from the one asked for) and the attach to BSD, after which the
// interface is registered once more.
struct IONetworkStack : IOService {
  std::vector<IOService *> published, named;
  bool refuse = false;
  unsigned requests = 0;
  IONetworkStack() : IOService("IONetworkStack") {}
  static bool seen(void *self, void *, IOService *s, IONotifier *)
  {
    auto &list = static_cast<IONetworkStack *>(self)->published;
    if (std::find(list.begin(), list.end(), s) == list.end()) list.push_back(s);
    return true;
  }
  void boot()
  {
    addMatchingNotification(gIOPublishNotification, serviceMatching("IONetworkInterface"), seen, this);
    registerService();
  }
  IOReturn name(IONetworkInterface *n, unsigned unit)
  {
    ++requests;
    if (refuse || n->ifp || std::find(published.begin(), published.end(), n) == published.end()) return kIOReturnError;
    auto taken = [&](unsigned u) {
      for (IOService *s : named) if (static_cast<IONetworkInterface *>(s)->ifp->unit == u) return true;
      return false;
    };
    while (taken(unit)) ++unit;
    if (!n->setUnitNumber(unit)) return kIOReturnError;
    n->ifp = new Ifnet{unit, macOf(n), 0, unsigned(named.size()) + 1, 0};
    named.push_back(n);
    n->setProperty("BSD Name", ("en" + std::to_string(unit)).c_str());
    n->registerService();
    return kIOReturnSuccess;
  }
  IOReturn setProperties(OSObject *o) override
  {
    auto *d = OSDynamicCast(OSDictionary, o);
    auto *unit = d ? OSDynamicCast(OSNumber, d->getObject("IOInterfaceUnit")) : nullptr;
    auto *where = d ? OSDynamicCast(OSString, d->getObject(kIOPathMatchKey)) : nullptr;
    IORegistryEntry *e = where ? IORegistryEntry::fromPath(where->text.c_str()) : nullptr;
    auto *n = OSDynamicCast(IONetworkInterface, e);
    return n && unit ? name(n, unit->unsigned32BitValue()) : kIOReturnError;
  }
};

// ------------------------------------------------------------------------------------------------------------- the drivers
struct iff_filter {
  void *iff_cookie; const char *iff_name; int iff_protocol;
  int (*iff_ioctl)(void *, ifnet_t, unsigned, unsigned long, void *);
  void (*iff_event)(void *, ifnet_t, unsigned, const void *);
  void (*iff_detached)(void *, ifnet_t);
};
using interface_filter_t = const void *;
static int iflt_attach(ifnet_t i, const iff_filter *, interface_filter_t *out) { ++i->attaches; *out = i; return 0; }
struct oid_list {};
struct sysctl_req;
struct sysctl_oid {
  oid_list *oid_parent; int oid_number, oid_kind; const char *oid_name;
  int (*oid_handler)(sysctl_oid *, void *, int, sysctl_req *); const char *oid_fmt, *oid_descr; int oid_version;
};
#ifndef OID_AUTO
#define OID_AUTO (-1)
#endif
#ifndef CTLFLAG_OID2
#define CTLFLAG_OID2 0
#endif
#ifndef SYSCTL_OID_VERSION
#define SYSCTL_OID_VERSION 1
#endif
static oid_list sysctl__machdep_children;
static void sysctl_register_oid(sysctl_oid *) {}
static sysctl_oid gOidTxPullState;
static bool gOidTxPullUp;
static int sysctlTxPullState(sysctl_oid *, void *, int, sysctl_req *) { return 0; }
static pianowifi::TxPullModel gTxPull;
static IOReturn ifaceConfigureOutputPullModel(IONetworkInterface *, unsigned, unsigned, unsigned, unsigned, unsigned) { return 0; }
static IOReturn ifaceStartOutputThread(IONetworkInterface *, unsigned) { return 0; }
static void ifaceSignalOutputThread(IONetworkInterface *, unsigned) {}
constexpr uint64_t kLinkSpeed = 1;
static piano_wifi_net_client gClient;
extern "C" int piano_wifi_net_attach_packets(const piano_wifi_net_client *c) { gClient = *c; return ENODEV; }   // no radio here

struct PianoWifi : IOService {
  PianoWifi() : IOService("PianoWifi") {}
  void publish();
};
struct PianoWifiEthernet : IOEthernetController {
  explicit PianoWifiEthernet(const char *c = "PianoWifiEthernet") : IOEthernetController(c) {}
  IOEthernetInterface *fInterface = nullptr;
  void *fWorkLoop = this;
  IOEthernetAddress fAddress = {};
  bool fAttached = false;
  uint64_t fLinkChanges = 0;
  IONetworkMedium *fMedium = nullptr, *fMedium11 = nullptr;
  bool fMedium11On = false;
  int fLinkState = PianoLinkDown;
  uint32_t fEapListeners = 0;
  int linkState() const { return fLinkState; }
  void counters(const char *) {}
  virtual void linkChanged(bool) {}
  void syncRunning(bool authorized, bool force = false);
  static int netPacketInput(void *, const uint8_t *, uint32_t, void *) { return 0; }
  static void netBatchFinish(void *, int, int) {}
  static void netLink(void *ctx, int up, const uint8_t *mac);
  static void netSent(void *, int) {}
  bool start(IOService *provider) override;
  void stop(IOService *) override {}
  IOReturn getHardwareAddress(IOEthernetAddress *a) override { *a = fAddress; return 0; }
};
struct PianoWifi80211 : PianoWifiEthernet {
  PianoWifi80211() : PianoWifiEthernet("PianoWifi80211 IO80211Controller PianoWifiEthernet") {}
  IONetworkInterface *fNetif = nullptr;
  interface_filter_t fFilter = nullptr;
  Call *fAttachCall = nullptr;
  char fIfName[16] = {};
  IONotifier *fPublished = nullptr;
  bool fRegistered = false;
  uint32_t fUcMode = pianowifi::a80211::kUcOffer | pianowifi::a80211::kUcControllerName;
  unsigned events = 0;
  bool stopping() const { return false; }
  uint32_t shengMode() const { return pianowifi::a80211::kShengBootDefault; }
  const char *awdlGrantList() const { return "airportd,wifip2pd"; }
  void noteIdentity(const char *) {}
  void postEvent(uint32_t, const pianowifi::a80211::LinkEvent & = {}) { ++events; }
  static int filterIoctl(void *, ifnet_t, unsigned, unsigned long, void *) { return 0; }
  static void eapEvent(void *, ifnet_t, unsigned, const void *) {}
  static void filterDetached(void *, ifnet_t) {}
  bool configureInterface(IONetworkInterface *n) override { fNetif = n; applyInterfaceBinding(true); return true; }
  void arm(thread_call_t c, unsigned) { c->armed = true; }
  static void attachTick(thread_call_param_t, thread_call_param_t);
  static bool interfacePublished(void *, void *, IOService *, IONotifier *);
  void attachStep();
  void applyInterfaceBinding(bool on);
  void watch();
  bool start(IOService *provider) override
  {
    fAttachCall = new Call{&PianoWifi80211::attachTick, this, false};
    w->calls.push_back(fAttachCall);
    if (!PianoWifiEthernet::start(provider)) return false;
    watch();
    return true;
  }
};
// PianoWifi::start's AWDL registration (level 8, PianoAwdl) stands beside the en0 properties; it does not name or publish en0.
struct Args { uint32_t level = 8; } gArgs;
static void awdlRegister() {}
struct Personality { const char *cls, *provider, *resource, *category; int score; };
#include "primary.inc"
#ifdef PRIMARY_BEFORE   // before: these drivers start at the radio's resource only, which nothing here publishes
bool PianoWifiEthernet::start(IOService *) { return false; }
void PianoWifiEthernet::netLink(void *, int, const uint8_t *) {}
void PianoWifiEthernet::syncRunning(bool, bool) {}
void PianoWifi80211::attachTick(void *, void *) {}
bool PianoWifi80211::interfacePublished(void *, void *, IOService *, IONotifier *) { return false; }
void PianoWifi80211::attachStep() {}
void PianoWifi80211::applyInterfaceBinding(bool) {}
void PianoWifi80211::watch() {}
#endif

// A registration: the publication's notifiers, at every one of them, then the best driver of each category that has none yet.
void IOService::registerService(IOOptionBits)
{
  if (std::find(w->services.begin(), w->services.end(), this) == w->services.end()) w->services.push_back(this);
  const auto notifiers = w->notifiers;
  for (IONotifier *n : notifiers) if (matches(n->matching, this)) n->handler(n->target, nullptr, this, n);
  std::map<std::string, const Personality *> best;
  for (const Personality &p : kPersonalities)
    if (isA(p.provider) && (!*p.resource || getProperty(p.resource)) && (!best[p.category] || best[p.category]->score < p.score))
      best[p.category] = &p;
  for (auto &[category, p] : best) {
    if (categories[category]) continue;
    IOEthernetController *d = std::strcmp(p->cls, "PianoWifi80211") ? new PianoWifiEthernet : new PianoWifi80211;
    categories[category] = d;
    CHECK(d->start(this));
  }
}

// ------------------------------------------------------------------------------------------------- configd's InterfaceNamer
struct Record { unsigned unit; std::string mac, path; };
struct Namer {
  std::vector<Record> db;
  bool available(const IOService *n, unsigned unit) const   // builtinAvailable
  {
    for (const Record &r : db) if (r.unit == unit) return r.path == n->path();
    return true;
  }
  static bool reserved(const IOService *n, unsigned &unit)   // NetworkInterfaceGetReservedRange, among the parents
  {
    for (const IOService *p = n->provider; p; p = p->provider)
      if (auto *d = dynamic_cast<OSData *>(p->getProperty("network-interface-unit-en"))) { memcpy(&unit, d->getBytesNoCopy(), 4); return true; }
    return false;
  }
  void replace(const IONetworkInterface *n)   // PersistentInterfaceListReplaceInterface
  {
    std::erase_if(db, [&](const Record &r) { return r.unit == n->ifp->unit || r.mac == macOf(n); });
    db.push_back({n->ifp->unit, macOf(n), n->path()});
  }
  void meet(IONetworkStack &stack)
  {
    const auto all = w->services;
    unsigned slots = 0;   // NetworkInterfacePrefixGetReservedUnits: the reserved slots of a prefix are kept off every other interface
    for (IOService *s : all) { unsigned u; if (s->isA("IONetworkInterface") && reserved(s, u) && u + 1 > slots) slots = u + 1; }
    for (IOService *s : all) {
      auto *n = dynamic_cast<IONetworkInterface *>(s);
      if (!n) continue;
      if (!n->ifp) {
        unsigned unit = ~0u, wanted;
        for (const Record &r : db) if (r.mac == macOf(n)) unit = r.unit;            // "Assigned unit N (from database)"
        if (unit == ~0u && reserved(n, wanted) && available(n, wanted)) unit = wanted;
        if (unit == ~0u) {                                                         // nameInterfaceUsingOther
          unit = slots;
          if (!yes(n, kIOBuiltin) || !available(n, unit)) for (const Record &r : db) if (r.unit >= unit) unit = r.unit + 1;
        }
        stack.name(n, unit);
        settle();
      }
      if (n->ifp) replace(n);
    }
  }
};

// ---------------------------------------------------------------------------------------------------------------- the boots
static const std::string kUnitMac("\x3c\x52\xa1\x7e\x91\xd4", 6), kUsbMac("\x3c\x52\xa1\x10\x33\x47", 6), kOldMac("\x02\x50\x49\x41\x4e\x01", 6);
struct Usb : IOEthernetController {
  Usb() : IOEthernetController("PianoUsbNet") {}
  IOReturn getHardwareAddress(IOEthernetAddress *a) override { memcpy(a->bytes, kUsbMac.data(), 6); return 0; }
};
struct Boot {
  World world;
  IONetworkStack stack;
  PianoWifi wifi;
  IOService usbNub{"IOUSBHostInterface"};
  Usb usb;
  IONetworkInterface *usbNet = nullptr;
  explicit Boot(const std::string *mac = &kUnitMac)
  {
    w = &world;
    logLines.clear();
    gChosen = new IORegistryEntry;
    if (mac) { OSData *d = OSData::withBytes(mac->data(), unsigned(mac->size())); gChosen->setProperty("mac-address-wifi0", d); }
    OSData *serial = OSData::withBytes("4f1c2ab9", 9);
    gChosen->setProperty("piano-hw-serial", serial);
  }
  void bsd() { stack.boot(); settle(); }
  void radio() { wifi.publish(); settle(); }
  void adapter() { usb.start(&usbNub); usb.attachInterface(&usbNet, false); usbNet->registerService(); settle(); }
  PianoWifi80211 *front() { return dynamic_cast<PianoWifi80211 *>(wifi.categories["PianoWifiEthernet"]); }
  IONetworkInterface *en0() { return front() ? front()->fInterface : nullptr; }
};

// The whole of what makes it a Mac's en0, and nothing of the unit's identity in what was logged.
static void checkPrimary(Boot &b, const std::string &mac)
{
  IONetworkInterface *n = b.en0();
  CHECK(n && n->ifp);
  if (!n || !n->ifp) return;
  CHECK(n->ifp->unit == 0 && n->name == "en0" && n->ifp->lladdr == mac);
  CHECK(yes(n, kIOBuiltin) && yes(n, kIOPrimaryInterface));
  CHECK(!b.usbNet || (!yes(b.usbNet, kIOBuiltin) && !yes(b.usbNet, kIOPrimaryInterface) && (!b.usbNet->ifp || b.usbNet->ifp->unit != 0)));
  // airportd's requests are answered on this interface, from its name on, by one filter
  CHECK(n->ifp->attaches == 1 && b.front()->fRegistered && !std::strcmp(b.front()->fIfName, "en0") && b.front()->events == 4);
  CHECK(std::find(b.world.services.begin(), b.world.services.end(), b.front()) != b.world.services.end());
  for (const std::string &line : logLines)
    for (const std::string *a : {&mac, &kUsbMac})
      for (unsigned i = 0; i < 5; ++i) {
        char pair[8];
        snprintf(pair, sizeof pair, "%02x:%02x", uint8_t((*a)[i]), uint8_t((*a)[i + 1]));
        CHECK(line.find(pair) == std::string::npos);
      }
  for (const std::string &line : logLines) CHECK(line.find("4f1c2ab9") == std::string::npos);
}

static Namer oldTablet()   // a database from before: en0 under the retired address, USB adapters behind it
{
  return Namer{{{0, kOldMac, "IOService:/IOResources/PianoWifi80211/en0"}, {1, "usb001", "IOService:/IOUSBHostInterface/PianoUsbNet/en1"},
                {2, "usb002", "IOService:/IOUSBHostInterface/PianoUsbNet/en2"}}};
}

int main()
{
  // Every order the three can come in, with no firmware at all, against each database a tablet can carry.
  const std::vector<Record> databases[] = {
      {},
      oldTablet().db,
      {{0, kUsbMac, "IOService:/IOUSBHostInterface/PianoUsbNet/en0"}},                                        // USB was en0 once
      {{0, kOldMac, "IOService:/IOResources/PianoWifi80211/en0"}, {3, kUnitMac, "IOService:/IOResources/PianoWifi80211/en3"}},
      {{0, kUnitMac, "IOService:/PianoWifi/PianoWifi80211/en0"}, {1, kUsbMac, "IOService:/IOUSBHostInterface/PianoUsbNet/en1"}},
  };
  unsigned boots = 0;
  for (const auto &db : databases) {
    for (const char *order : {"wsu", "wus", "swu", "suw", "uws", "usw"}) {   // w Wi-Fi's driver, s the network stack, u the USB adapter
      Boot b;
      for (const char *c = order; *c; ++c) *c == 'w' ? b.radio() : *c == 's' ? b.bsd() : b.adapter();
      Namer namer{db};
      namer.meet(b.stack);   // configd comes last: it is a process
      checkPrimary(b, kUnitMac);
      CHECK(b.usbNet->ifp && b.usbNet->ifp->unit >= 1);
      unsigned zero = 0;
      for (const Record &r : namer.db) if (r.unit == 0) { ++zero; CHECK(r.mac == kUnitMac); }   // the database is healed
      CHECK(zero == 1);
      ++boots;
    }
  }
  {   // the interface exists for TimeSync's clock before the network stack does: login never waits for the radio
    Boot b;
    b.radio();
    CHECK(b.en0() && yes(b.en0(), kIOBuiltin) && !b.en0()->ifp && !b.stack.requests);
    CHECK(b.en0() && macOf(b.en0()) == kUnitMac);
    CHECK(b.front() && !b.front()->fRegistered);
  }
  {   // no address in the device tree: one made from the serial, never the shared constant
    Boot b(nullptr);
    b.radio();
    b.bsd();
    const auto made = pianounitmac::resolve(nullptr, 0, "4f1c2ab9", 9);
    CHECK(made.source == pianounitmac::kSourceSerial && !pianounitmac::sharedConstant(made.mac));
    checkPrimary(b, std::string(reinterpret_cast<const char *>(made.mac), 6));
  }
  for (bool refuse : {true, false}) {   // the kernel's request refused, or never made: configd keeps the reserved unit for Wi-Fi
    Boot b;
    b.stack.refuse = refuse;
    b.world.noThreads = !refuse;
    b.adapter();
    b.bsd();
    b.radio();
    CHECK(b.en0() && !b.en0()->ifp);
    b.stack.refuse = false;
    Namer namer;
    namer.meet(b.stack);
    checkPrimary(b, kUnitMac);
  }
  {   // a join profile with an address of its own, then a network without one
    Boot b;
    b.radio();
    b.bsd();
    const std::string own("\x3a\x11\x22\x90\x71\xc5", 6);
    auto link = [&](int up, const std::string &mac) { PianoWifiEthernet::netLink(b.front(), up, reinterpret_cast<const uint8_t *>(mac.data())); };
    if (b.en0() && b.en0()->ifp) {
      link(PianoLinkEap, own);
      CHECK(b.en0()->ifp->lladdr == kUnitMac);   // nothing before the port opens
      link(PianoLinkData, own);
      CHECK(b.en0()->ifp->lladdr == own && (b.en0()->ifp->flags & IFF_RUNNING) && b.front()->link == (kIONetworkLinkValid | kIONetworkLinkActive));
      link(PianoLinkDown, own);
      CHECK(!(b.en0()->ifp->flags & IFF_RUNNING));
      refuseAddress = EBUSY;
      link(PianoLinkData, kUnitMac);
      CHECK(b.en0()->ifp->lladdr == own);
      refuseAddress = 0;
      link(PianoLinkData, kUnitMac);   // the next link callback asks again
    }
    checkPrimary(b, kUnitMac);
    for (const std::string &line : logLines) CHECK(line.find("71:c5") == std::string::npos && line.find("3a:11") == std::string::npos);
  }
  if (failures) {
    std::printf("primary_host: %d check(s) FAILED\n", failures);
    return 1;
  }
  std::printf("primary_host: %u boots and 5 more scenarios passed\n", boots);
  return 0;
}
