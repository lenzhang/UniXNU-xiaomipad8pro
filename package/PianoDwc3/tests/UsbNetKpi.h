// SPDX-License-Identifier: BSD-2-Clause-Patent
// The parts of XNU and IONetworkingFamily that PianoUsbNet.cpp calls, for usbnet_stats_host.cpp. Interface statistics follow
// xnu-12377 (bsd/net/dlil_input.c, kpi_interface.c): under IFCAP_SKYWALK the input thread does not sync the family's packet and
// byte counts into the ifnet, without it it does. The bytes out are counted when the stack hands the frame to the family, before
// the driver sees it, and once however often the driver stalls it (the donor's 813422ac measured them on this queue model).
#pragma once
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using UInt32 = unsigned int;
using IOOptionBits = unsigned int;
using IOReturn = int;
using IOMediumType = unsigned int;
using errno_t = int;
using kern_return_t = int;
using wait_result_t = int;
using thread_t = void *;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr UInt32 kIOReturnOutputSuccess = 0, kIOReturnOutputDropped = 1, kIOReturnOutputStall = 2;
constexpr kern_return_t KERN_SUCCESS = 0;
constexpr int THREAD_UNINT = 0, MBUF_DONTWAIT = 1;
constexpr unsigned kMillisecondScale = 1000000;
constexpr unsigned kIOMediumEthernetAuto = 0x20, kIOMediumOptionFullDuplex = 0x100000;
constexpr unsigned kIONetworkLinkValid = 1, kIONetworkLinkActive = 2, kIONetworkFeatureNoBSDWait = 1;
constexpr const char *kIOBuiltin = "IOBuiltin", *kIOPrimaryInterface = "IOPrimaryInterface", *kIOBSDNameKey = "BSD Name",
                     *kIOBSDKey = "IOBSD";
constexpr uint32_t IFCAP_SKYWALK = 0x00400;   // net/if.h

#define IOLog(...) ((void)std::snprintf(nullptr, 0, __VA_ARGS__))
#define OSDeclareDefaultStructors(c)
#define OSDefineMetaClassAndStructors(c, s)
#define OSTypeAlloc(c) (new c)
#define OSDynamicCast(c, o) (dynamic_cast<c *>(o))
#define OSSafeReleaseNULL(o) do { if (o) (o)->release(); (o) = nullptr; } while (0)

// ---- the kernel ----
struct IOLock {
  std::mutex m;
  std::condition_variable cv;
  unsigned sleepers = 0;   // under m
};
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->m.lock(); }
inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }
inline void IOLockWakeup(IOLock *l, void *, bool) { l->cv.notify_all(); }
inline int IOLockSleep(IOLock *l, void *, int)
{
  std::unique_lock<std::mutex> held(l->m, std::adopt_lock);
  ++l->sleepers;
  l->cv.wait(held);
  --l->sleepers;
  held.release();
  return 0;
}
inline int IOLockSleepDeadline(IOLock *l, void *, uint64_t, int)
{
  std::unique_lock<std::mutex> held(l->m, std::adopt_lock);
  l->cv.wait_for(held, std::chrono::milliseconds(1));
  held.release();
  return 0;
}
inline void *IOMallocData(size_t n) { return std::calloc(1, n); }
inline void IOFreeData(void *p, size_t) { std::free(p); }
inline uint64_t mach_absolute_time() { return 0; }
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
inline void clock_interval_to_deadline(unsigned, unsigned, uint64_t *deadline) { *deadline = 1; }
inline kern_return_t kernel_thread_start(void (*f)(void *, wait_result_t), void *arg, thread_t *)
{
  std::thread(f, arg, 0).detach();
  return KERN_SUCCESS;
}
inline void thread_deallocate(thread_t) {}

struct Mbuf { std::string bytes; };
using mbuf_t = Mbuf *;
inline size_t mbuf_pkthdr_len(mbuf_t m) { return m->bytes.size(); }
inline errno_t mbuf_copydata(mbuf_t m, size_t off, size_t n, void *to)
{
  if (off + n > m->bytes.size()) return 1;
  std::memcpy(to, m->bytes.data() + off, n);
  return 0;
}
inline errno_t mbuf_copyback(mbuf_t m, size_t off, size_t n, const void *from, int)
{
  std::memcpy(m->bytes.data() + off, from, n);
  return 0;
}

// An ifnet with 64-bit counters, as if_data_internal.
struct Ifnet {
  uint32_t capabilities = 0;
  std::atomic<uint64_t> ipackets = 0, ibytes = 0, opackets = 0, obytes = 0;
};
using ifnet_t = Ifnet *;
inline uint32_t ifnet_capabilities_supported(ifnet_t i) { return i->capabilities; }
inline errno_t ifnet_stat_increment_in(ifnet_t i, uint32_t packets, uint32_t bytes, uint32_t)
{
  i->ipackets += packets;
  i->ibytes += bytes;
  return 0;
}
inline errno_t ifnet_stat_increment_out(ifnet_t i, uint32_t packets, uint32_t bytes, uint32_t)
{
  i->opackets += packets;
  i->obytes += bytes;
  return 0;
}

// ---- IOKit ----
struct OSObject {
  virtual ~OSObject() = default;
  void release() {}
};
struct OSString : OSObject {
  std::string s;
  static OSString *withCString(const char *c) { auto *o = new OSString; o->s = c; return o; }
  const char *getCStringNoCopy() const { return s.c_str(); }
};
struct OSDictionary : OSObject {
  static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
};
class IOService : public OSObject {
public:
  static OSDictionary *resourceMatching(const char *) { return new OSDictionary; }
  static IOService *waitForMatchingService(OSDictionary *) { return new IOService; }
  virtual bool init(OSDictionary *) { return true; }
  virtual bool start(IOService *) { return true; }
  virtual bool attach(IOService *) { return true; }
  virtual void detach(IOService *) {}
  void registerService() {}
  uint64_t getRegistryEntryID() const { return 1; }
};
struct IOWorkLoop : OSObject {
  std::recursive_mutex gate;
  using Action = IOReturn (*)(OSObject *, void *, void *, void *, void *);
  static IOWorkLoop *workLoop() { return new IOWorkLoop; }
  IOReturn runAction(Action action, OSObject *owner)
  {
    std::lock_guard<std::recursive_mutex> held(gate);
    return action(owner, nullptr, nullptr, nullptr, nullptr);
  }
};
struct IONetworkMedium : OSObject {
  static IONetworkMedium *medium(IOMediumType, uint64_t) { return new IONetworkMedium; }
  static bool addMedium(OSDictionary *, IONetworkMedium *) { return true; }
};
struct IOEthernetAddress { uint8_t bytes[6]; };

using IOOutputAction = UInt32 (OSObject::*)(mbuf_t, void *);
struct IOOutputQueue : OSObject {};
// The driver reaches these methods through its __asm declarations, so their names are the shipped family's.
class IOBasicOutputQueue : public IOOutputQueue {
public:
  enum { kServiceAsync = 1 };
  static IOBasicOutputQueue *withTarget(OSObject *target, IOOutputAction action, UInt32)
  {
    auto *q = new IOBasicOutputQueue;
    q->target = target;
    q->action = action;
    return q;
  }
  bool start();
  bool stop();
  bool service(IOOptionBits);
  UInt32 flush();
  bool setCapacity(UInt32);
  UInt32 getDropCount();
  void enqueue(mbuf_t);
  unsigned retries = 0;

private:
  void drain();
  std::recursive_mutex m;
  OSObject *target = nullptr;
  IOOutputAction action = nullptr;
  std::deque<mbuf_t> waiting;
  bool running = false, stalled = false;
  UInt32 capacity = 0, drops = 0;
};

struct IONetworkInterface;
struct IOEthernetController : IOService {
  virtual bool createWorkLoop() = 0;
  virtual IOOutputQueue *createOutputQueue() = 0;
  virtual IOWorkLoop *getWorkLoop() const = 0;
  virtual IOReturn getHardwareAddress(IOEthernetAddress *) = 0;
  virtual IOReturn enable(IONetworkInterface *) = 0;
  virtual IOReturn disable(IONetworkInterface *) = 0;
  virtual UInt32 getFeatures() const = 0;
  virtual UInt32 outputPacket(mbuf_t, void *) = 0;
  virtual IOReturn setPromiscuousMode(bool) = 0;
  virtual IOReturn setMulticastMode(bool) = 0;
  virtual IOReturn setMulticastList(IOEthernetAddress *, UInt32) = 0;
  virtual const OSString *newVendorString() const = 0;
  virtual const OSString *newModelString() const = 0;

  bool start(IOService *) override { queue = createOutputQueue(); return createWorkLoop(); }
  IOOutputQueue *getOutputQueue() const { return queue; }
  bool publishMediumDictionary(OSDictionary *) { return true; }
  bool setSelectedMedium(IONetworkMedium *) { return true; }
  bool setLinkStatus(unsigned, IONetworkMedium *, uint64_t = 0) { return true; }
  bool attachInterface(IONetworkInterface **, bool);
  mbuf_t allocatePacket(UInt32 n)
  {
    if (failAllocations) { --failAllocations; return nullptr; }
    auto *m = new Mbuf;
    m->bytes.resize(n);
    return m;
  }
  void freePacket(mbuf_t m) { delete m; }

  IOOutputQueue *queue = nullptr;
  unsigned failAllocations = 0;
};

struct IONetworkInterface : IOService {
  Ifnet ifnet;
  IOEthernetController *controller = nullptr;
  std::vector<std::string> input;   // what reached the stack (the driver's thread, read once it sleeps)
  OSString *name = OSString::withCString("en1");

  ifnet_t getIfnet() const { return const_cast<ifnet_t>(&ifnet); }
  void setProperty(const char *, bool) {}
  OSObject *getProperty(const char *) const { return name; }
  UInt32 inputPacket(mbuf_t m, UInt32 length)
  {
    assert(length == m->bytes.size());
    if (!(ifnet.capabilities & IFCAP_SKYWALK)) {   // dlil_input_stats_sync
      ++ifnet.ipackets;
      ifnet.ibytes += length;
    }
    input.push_back(m->bytes);
    delete m;
    return 1;
  }
  // The stack sends one frame.
  void output(const std::string &frame)
  {
    ifnet.obytes += frame.size();
    static_cast<IOBasicOutputQueue *>(controller->queue)->enqueue(new Mbuf{frame});
  }
};
struct IOEthernetInterface : IONetworkInterface {};
