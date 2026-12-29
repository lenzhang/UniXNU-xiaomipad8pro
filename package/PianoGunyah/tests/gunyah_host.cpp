// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU-piano contributors. All rights reserved.
// The driver's own sources against a hypervisor and a resource manager (RM) that keep the rules of the real ones: what is lent is the
// guest's until it is reclaimed, a running machine gives nothing back, and what the host then frees or writes ends the test
// (host_kernel.h). Every scenario is a process of its own, started from the driver's start().
#include "host_kernel.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <deque>
#include <functional>
#include <map>
#include <string>

#include "GunyahRm.cpp"
#include "GunyahMachine.cpp"
#include "PianoGunyah.cpp"

// ------------------------------------------------------------------------------------------------------- the interrupt controller
struct Spi {
  void (*handler)(void *);
  void *context;
  bool masked, pending;
};
static std::mutex gSpiLock;
static std::map<uint32_t, Spi> gSpis;
static size_t gSpiSlots = 36;
extern "C" IOReturn armcpu_spi_attach(uint32_t id, bool edge, void (*handler)(void *), void *context, uint32_t *, uint64_t *)
{
  std::lock_guard<std::mutex> held(gSpiLock);
  CHECK(edge);
  if (gSpis.count(id)) return kIOReturnExclusiveAccess;
  if (gSpis.size() >= gSpiSlots) return kIOReturnNoResources;
  gSpis[id] = {handler, context, false, false};
  return kIOReturnSuccess;
}
extern "C" IOReturn armcpu_spi_mask(uint32_t id, bool masked)
{
  Spi fire = {};
  {
    std::lock_guard<std::mutex> held(gSpiLock);
    CHECK(gSpis.count(id));
    Spi &s = gSpis[id];
    s.masked = masked;
    if (!masked && s.pending) {
      s.pending = false;
      fire = s;
    }
  }
  if (fire.handler) fire.handler(fire.context);
  return kIOReturnSuccess;
}
static void fireSpi(uint32_t id)
{
  Spi fire = {};
  {
    std::lock_guard<std::mutex> held(gSpiLock);
    auto s = gSpis.find(id);
    if (s == gSpis.end()) return;
    if (s->second.masked) s->second.pending = true;
    else fire = s->second;
  }
  if (fire.handler) fire.handler(fire.context);
}
static size_t enabledLines()
{
  std::lock_guard<std::mutex> held(gSpiLock);
  size_t n = 0;
  for (const auto &s : gSpis) n += !s.second.masked;
  return n;
}

static std::atomic<int> gHolds{0}, gHoldsEver{0};
extern "C" int piano_cpuidle_latency_hold(uint32_t us)
{
  CHECK(us == 44);
  ++gHoldsEver;
  CHECK(++gHolds == 1);
  return 3;
}
extern "C" void piano_cpuidle_latency_release(int handle)
{
  CHECK(handle == 3);
  CHECK(--gHolds == 0);
}

// ------------------------------------------------------------------------------------------------------------------------- the RM
enum class Fail { none, refuse, lose, unsent };
enum class State { load, configured, ready, running, exited, resetting, reset };
struct Parcel {
  uint16_t vm;
  Owner owner;
  std::vector<MemEntry> entries;
  bool complete;
};
struct Vm {
  State state;
  std::vector<uint64_t> caps;
};
struct FakeRm {
  static constexpr uint64_t kTx = 0x11, kRx = 0x22, kBell = 0x7000;
  std::recursive_mutex lock;
  std::deque<std::vector<uint8_t>> queue;
  std::vector<uint8_t> request;
  std::map<uint32_t, Parcel> parcels;
  std::map<uint16_t, Vm> vms;
  struct Cpu {
    uint16_t vm;
    uint32_t virq;
    unsigned step;
    bool inside;
  };
  std::map<uint64_t, Cpu> cpus;   // by capability; one that is gone was revoked
  uint32_t nextHandle = 1;
  uint16_t nextVm = 64;
  uint64_t nextCap = 0x1000;
  unsigned vcpus = 4, sends = 0, requests = 0, failAt = ~0u, bells = 0, longest = 0;
  Fail how = Fail::none;
  uint32_t failed = 0;
  bool idle = false, guestExits = false, reject = false;
  uint32_t skipReply = 0, skipNotice = 0, stallTx = 0;
  std::atomic<bool> stallCpu{false}, cpuWaiting{false};
  std::function<void(std::vector<uint8_t> &)> secondResources;
  std::vector<uint32_t> seen;

  void post(uint8_t type, uint16_t seq, uint32_t message, const std::vector<uint8_t> &payload)
  {
    size_t at = 0;
    unsigned more = payload.empty() ? 0 : unsigned((payload.size() - 1) / 232);
    do {
      const size_t n = IOMin(payload.size() - at, size_t(232));
      std::vector<uint8_t> m = {0x21, uint8_t((at ? 0 : type) | more << 2), uint8_t(seq), uint8_t(seq >> 8), uint8_t(message),
                                uint8_t(message >> 8), uint8_t(message >> 16), uint8_t(message >> 24)};
      m.insert(m.end(), payload.begin() + long(at), payload.begin() + long(at + n));
      queue.push_back(m);
      at += n;
    } while (at < payload.size());
  }
  template <class T>
  static void put(std::vector<uint8_t> &v, T x)
  {
    const uint8_t *p = reinterpret_cast<const uint8_t *>(&x);
    v.insert(v.end(), p, p + sizeof x);
  }
  uint32_t word(size_t i) const
  {
    uint32_t v;
    CHECK(request.size() >= 8 + 4 * i + 4);
    memcpy(&v, request.data() + 8 + 4 * i, 4);
    return v;
  }
  void notify(uint32_t message, uint16_t vm, uint8_t status)
  {
    if (message == skipNotice) {
      // The RM completed the operation and would accept a reclaim, but the driver has no confirmation.
      if (status == kReset) vms[vm].state = State::reset;
      return;
    }
    std::thread([=, this] {
      std::this_thread::sleep_for(std::chrono::microseconds(rand() % 200));
      {
        std::lock_guard<std::recursive_mutex> held(lock);
        if (status == kReset) vms[vm].state = State::reset;
        std::vector<uint8_t> p;
        put(p, vm);
        put(p, uint16_t(0));
        put(p, status);
        post(3, 0, message, p);
      }
      fireSpi(993);
    }).detach();
  }
  bool take(uint16_t vm, Owner owner, size_t at, uint32_t n, Parcel &into)
  {
    std::lock_guard<std::mutex> held(gPhysical);
    CHECK(n && n <= 512 && request.size() >= 8 + 4 * at + 16ull * n);
    for (uint32_t i = 0; i < n; ++i) {
      MemEntry e;
      memcpy(&e, request.data() + 8 + 4 * at + 16ull * i, sizeof e);
      CHECK(e.bytes && e.base % 0x10000 == 0 && e.bytes % 0x10000 == 0);
      for (uint64_t pa = e.base; pa < e.base + e.bytes; pa += page_size) {
        vm_page &p = gPages[(pa - kPhysical) >> page_shift];
        CHECK(p.owner == Owner::host);   // lent twice, or never allocated
        p.owner = owner;
        p.vm = vm;
      }
      into.entries.push_back(e);
    }
    return true;
  }
  // The effect of a request; an error of the RM, or 0.
  uint32_t act(uint32_t message, std::vector<uint8_t> &answer)
  {
    const auto vmOf = [&](uint16_t id) { return vms.count(id) ? &vms[id] : nullptr; };
    switch (message) {
      case kVmGetVmid: put(answer, uint32_t(3)); return 0;
      case kVmAllocVmid: {
        CHECK(word(0) == 0);
        vms[nextVm] = {State::load, {}};
        put(answer, uint32_t(nextVm++));
        return 0;
      }
      case kMemLend:
      case kMemShare: {
        const bool share = message == kMemShare;
        const uint16_t vm = uint16_t(word(3));
        CHECK(word(1) == (share ? PIANO_GUNYAH_SHARED_LABEL : 0) && word(2) == (share ? 2 : 1));
        CHECK(word(3) >> 16 == (share ? 6u : 7u) && (!share || word(4) == (3 | 7 << 16)));
        if (!vmOf(vm) || vmOf(vm)->state != State::load) return 2;
        const size_t at = share ? 5 : 4;
        Parcel p = {vm, share ? Owner::shared : Owner::lent, {}, !(word(0) >> 16 & 2)};
        take(vm, p.owner, at + 1, word(at), p);
        longest = longest > p.entries.size() ? longest : unsigned(p.entries.size());
        parcels[nextHandle] = p;
        put(answer, nextHandle++);
        return 0;
      }
      case kMemAppend: {
        if (!parcels.count(word(0)) || parcels[word(0)].complete) return 3;
        Parcel &p = parcels[word(0)];
        take(p.vm, p.owner, 3, word(2), p);
        longest = longest > p.entries.size() ? longest : unsigned(p.entries.size());
        p.complete = word(1) & 1;
        return 0;
      }
      case kVmConfigImage: {
        Vm *vm = vmOf(uint16_t(word(0)));
        if (!vm || vm->state != State::load || !parcels.count(word(1)) || !parcels[word(1)].complete) return 4;
        vm->state = State::configured;
        return 0;
      }
      case kVmInit: {
        Vm *vm = vmOf(uint16_t(word(0)));
        if (!vm || vm->state != State::configured) return 5;
        vm->state = State::ready;
        for (unsigned i = 0; i < vcpus; ++i) {
          vm->caps.push_back(nextCap);
          cpus[nextCap++] = {uint16_t(word(0)), 700 + i, 0, false};
        }
        notify(kNotifyVmStatus, uint16_t(word(0)), kVmReady);   // which only repeats, and comes late
        return 0;
      }
      case kVmGetHypResources: {
        Vm *vm = vmOf(uint16_t(word(0)));
        if (!vm || vm->state != State::ready) return 6;
        put(answer, uint32_t(vm->caps.size() + 2));
        for (uint64_t cap : vm->caps) put(answer, HypResource{kVcpu, 0, 0, 0, 0, cap, 0, cpus[cap].virq, 0, 0});
        for (uint32_t b = 0; b < 2; ++b) put(answer, HypResource{kBellTx, 0, 0, 0, 0x40 + b, kBell + b, 0, 0, 0, 0});
        if (secondResources && seen.size() >= 2 && seen[seen.size() - 2] == message) secondResources(answer);
        return 0;
      }
      case kVmStart: {
        Vm *vm = vmOf(uint16_t(word(0)));
        if (!vm || vm->state != State::ready) return 7;
        vm->state = State::running;
        if (guestExits) exit(uint16_t(word(0)));
        return 0;
      }
      case kVmStop: {
        Vm *vm = vmOf(uint16_t(word(0)));
        CHECK(word(0) >> 16 == 1 && word(1) == 3);
        if (!vm || vm->state != State::running) return 8;
        exit(uint16_t(word(0)));
        return 0;
      }
      case kVmReset: {
        Vm *vm = vmOf(uint16_t(word(0)));
        if (!vm || vm->state == State::running || vm->state >= State::resetting || vm->state == State::load) return 9;
        for (uint64_t cap : vm->caps) {
          CHECK(!cpus[cap].inside);
          cpus.erase(cap);
        }
        vm->state = State::resetting;   // done when the notification says so; until then it keeps its memory
        notify(kNotifyVmStatus, uint16_t(word(0)), kReset);
        return 0;
      }
      case kMemReclaim: {
        CHECK(word(0));
        if (!parcels.count(word(0))) return 10;
        const Parcel &p = parcels[word(0)];
        if (vms.count(p.vm) && vms[p.vm].state != State::load && vms[p.vm].state != State::reset) return 11;
        {
          std::lock_guard<std::mutex> held(gPhysical);
          for (const MemEntry &e : p.entries)
            for (uint64_t pa = e.base; pa < e.base + e.bytes; pa += page_size) gPages[(pa - kPhysical) >> page_shift].owner = Owner::host;
        }
        parcels.erase(word(0));
        return 0;
      }
      case kVmDeallocVmid: {
        Vm *vm = vmOf(uint16_t(word(0)));
        if (!vm || (vm->state != State::load && vm->state != State::reset)) return 12;
        for (const auto &p : parcels)
          if (p.second.vm == uint16_t(word(0))) return 13;
        vms.erase(uint16_t(word(0)));
        return 0;
      }
    }
    CHECK(!"a request that the driver should not make");
    return 1;
  }
  void exit(uint16_t vm)
  {
    vms[vm].state = State::exited;
    notify(kNotifyVmExited, vm, 0);
  }
  Registers send(uint64_t bytes, const uint8_t *from, bool push)
  {
    bool full, stalled, answer = false;
    {
      std::lock_guard<std::recursive_mutex> held(lock);
      uint32_t message;
      memcpy(&message, from + 4, 4);
      const bool first = (from[1] & 3) == 1;
      if (first) {
        CHECK(request.empty());
        seen.push_back(message);
        if (requests++ == failAt) failed = message;
        else failed = 0;
        if (failed && how == Fail::unsent) return {{1, 0, 0, 0, 0}};
        request.assign(from, from + bytes);
      } else {
        CHECK((from[1] & 3) == 0 && !memcmp(request.data() + 2, from + 2, 6));
        request.insert(request.end(), from + 8, from + bytes);
      }
      CHECK(bytes <= 240 && (push || bytes == 240));
      stalled = message == stallTx;
      full = ++sends % 3 == 0 || stalled;
      if (push) {
        uint16_t seq;
        memcpy(&seq, from + 2, 2);
        std::vector<uint8_t> reply(4), data;
        uint32_t error = failed && how == Fail::refuse ? 22 : act(message, data);
        if (error == 22 && message == kVmStop) exit(uint16_t(word(0)));   // why it refuses that: the machine is on its way out already
        memcpy(reply.data(), &error, 4);
        if (!error) reply.insert(reply.end(), data.begin(), data.end());
        if (failed && how == Fail::lose) {   // its first fragment of two, and then a message of another kind
          reply.resize(300);
          post(2, seq, message, reply);
          queue.pop_back();
          post(3, 0, kNotifyVmStatus, {0, 0, 0, 0, 0});
        } else if (message != skipReply) {
          post(2, seq, message, reply);
        }
        request.clear();
        answer = true;
      }
    }
    if (full && !stalled) std::thread([] { fireSpi(992); }).detach();
    if (answer) fireSpi(993);
    return {{kOk, !full, 0, 0, 0}};
  }
  Registers receive(uint8_t *to)
  {
    std::lock_guard<std::recursive_mutex> held(lock);
    if (queue.empty()) return {{kMsgqEmpty, 0, 0, 0, 0}};
    memcpy(to, queue.front().data(), queue.front().size());
    const uint64_t n = queue.front().size();
    queue.pop_front();
    return {{kOk, n, !queue.empty(), 0, 0}};
  }
  Registers run(uint64_t cap, uint64_t resume)
  {
    uint32_t virq;
    unsigned step;
    {
      std::lock_guard<std::recursive_mutex> held(lock);
      CHECK(cpus.count(cap));   // else it was revoked: a vCPU thread outlived the machine
      Cpu &c = cpus[cap];
      if (vms[c.vm].state != State::running) return {{30, 0, 0, 0, 0}};
      CHECK(!c.inside);
      c.inside = true;
      virq = c.virq;
      step = c.step;
    }
    if (stallCpu) {
      cpuWaiting = true;
      while (stallCpu) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    std::this_thread::yield();
    std::lock_guard<std::recursive_mutex> held(lock);
    Cpu &c = cpus[cap];
    c.inside = false;
    if (idle) return {{kOk, kExpectsWakeup, 0, 0, 0}};
    ++c.step;
    switch (step % 8) {
      case 0: return {{kOk, kMmioWrite, 0x1c000050, 4, step}};
      case 1: return {{kOk, kMmioRead, 0x1c000060, 4, 0}};
      case 2: return {{kRetry, 0, 0, 0, 0}};   // before it took the answer
      case 3: CHECK(resume == 0x55); return {{kOk, kReady, 0, 0, 0}};
      case 4:
        CHECK(!resume);
        std::thread([virq] { fireSpi(virq); }).detach();
        return {{kOk, kExpectsWakeup, 0, 0, 0}};
      case 5: {
        uint64_t count, hz;
        systemCounter(&count, &hz);
        return {{kOk, kExpectsWakeupOrTimeout, 0, 0, count + hz / 10000}};
      }
      case 6: return {{kOk, kBlocked, 0, 0, 0}};
      default: return {{kOk, kExpectsWakeupOrTimeout, 0, 0, 1}};   // over already
    }
  }
};
static FakeRm gRm;
static uint64_t gApi = 1;

namespace gunyah {
void systemCounter(uint64_t *count, uint64_t *hz)
{
  *hz = 19200000;
  *count = mach_absolute_time() / 1000 * 192 / 10;
}
Registers hvc(uint64_t call, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
  switch (call) {
    case kHypIdentify: return {{gApi, 0, 0, 0, 0}};
    case kMsgqSend: CHECK(a == FakeRm::kTx); return gRm.send(b, reinterpret_cast<const uint8_t *>(c), d & 1);
    case kMsgqRecv: CHECK(a == FakeRm::kRx && c == 240); return gRm.receive(reinterpret_cast<uint8_t *>(b));
    case kVcpuRun: return gRm.run(a, b);
    case kBellSend:
      CHECK(b == 1 && (a == FakeRm::kBell || a == FakeRm::kBell + 1));
      ++gRm.bells;
      return {{kOk, 0, 0, 0, 0}};
  }
  CHECK(!"a hypercall that the driver should not make");
  return {};
}
}  // namespace gunyah

// -------------------------------------------------------------------------------------------------------------------- the process
static PianoGunyah *gService;
constexpr uint64_t MiB = 1 << 20;

static OSData *describe()
{
  static const uint8_t cells[40] = {0, 0, 0, 0, 0, 0, 0, 0x11, 0, 0, 0, 0, 0, 0, 0, 0x22, 0, 0, 0, 0,
                                    0, 0, 3, 0xc0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 3, 0xc1, 0, 0, 0, 1};
  OSData *d = new OSData;
  d->bytes.assign(cells, cells + sizeof cells);
  return d;
}
template <class Until>
static void eventually(Until until)
{
  const uint64_t end = mach_absolute_time() + 10 * NSEC_PER_SEC;
  while (!until()) {
    CHECK(mach_absolute_time() < end);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
}
static void boot()
{
  gProperty = describe();
  gService = new PianoGunyah;
  CHECK(gService->start(nullptr));
  eventually([] { return gService->registered.load(); });
}

struct Process {
  IOUserClient *client = nullptr;
  std::vector<std::thread> threads;
  std::mutex lock;
  std::vector<HostThread *> known;
  std::atomic<unsigned> live{0}, loops{0};
  std::atomic<bool> dying{false};

  IOReturn open(void *security = &gRm) { return gService->newUserClient(nullptr, security, 0, nullptr, &client); }
  IOReturn call(uint32_t selector, std::vector<uint64_t> in, unsigned out = 0, uint64_t *results = nullptr, const void *bytes = nullptr,
                uint32_t size = 0, IOMemoryDescriptor *big = nullptr)
  {
    uint64_t none[4] = {};
    IOExternalMethodArguments a = {};
    a.scalarInput = in.data();
    a.scalarInputCount = uint32_t(in.size());
    a.scalarOutput = results ? results : none;
    a.scalarOutputCount = out;
    a.structureInput = bytes;
    a.structureInputSize = size;
    a.structureInputDescriptor = big;
    return client->externalMethod(selector, &a, nullptr, nullptr, nullptr);
  }
  IOReturn load(uint64_t offset, uint64_t bytes)
  {
    IOMemoryDescriptor *d = new IOMemoryDescriptor;
    d->user.assign(bytes, 0x5a);
    const IOReturn rc = call(kPianoGunyahLoad, {offset}, 0, nullptr, nullptr, 0, d);
    CHECK(!d->prepared && d->count == 1);
    d->release();
    return rc;
  }
  IOReturn begin(uint64_t bytes = 6 * MiB, uint64_t shared = PIANO_GUNYAH_SHARED)
  {
    IOReturn rc = call(kPianoGunyahCreate, {bytes, shared});
    if (rc == kIOReturnSuccess) rc = load(0x1234, 100000);
    if (rc != kIOReturnSuccess) return rc;
    uint64_t vcpus = 0;
    rc = call(kPianoGunyahStart, {0, 4096}, 1, &vcpus);
    CHECK(rc != kIOReturnSuccess || vcpus == gRm.vcpus);
    return rc;
  }
  void vcpu(uint64_t index)
  {
    HostThread *self = current_thread();
    {
      std::lock_guard<std::mutex> held(lock);
      known.push_back(self);
      if (dying) self->aborted = true;
    }
    ++live;
    uint64_t value = 0;
    for (;;) {
      uint64_t event[4] = {};
      const IOReturn rc = call(kPianoGunyahRun, {index, value}, 4, event);
      if (rc != kIOReturnSuccess) break;
      ++loops;
      if (event[0] == kPianoGunyahEventExit) break;
      if (dying) break;   // the signal is taken on the way out of the kernel
      value = event[0] == kPianoGunyahEventNone ? event[3] : event[0] == kPianoGunyahEventRead ? 0x55 : 0;
    }
    std::lock_guard<std::mutex> held(lock);
    for (HostThread *&t : known)
      if (t == self) t = nullptr;
  }
  void run()
  {
    for (unsigned i = 0; i < gRm.vcpus; ++i) threads.emplace_back([this, i] { vcpu(i); });
  }
  void join()
  {
    for (std::thread &t : threads) t.join();
    threads.clear();
  }
  IOReturn close()
  {
    if (!client) return kIOReturnSuccess;
    const IOReturn rc = client->clientClose();
    join();
    client->release();
    client = nullptr;
    return rc;
  }
  // SIGKILL: every thread is aborted wherever it is, and the kernel closes the connection while some are still inside.
  void kill()
  {
    {
      std::lock_guard<std::mutex> held(lock);
      dying = true;
      for (HostThread *t : known)
        if (t) hostAbort(t);
    }
    close();
  }
};

struct Books {
  int64_t pages = wiredPages(), heap = gHeap;
  int objects = gObjects;
  size_t lines = enabledLines();
  void balance(const char *what) const
  {
    if (wiredPages() != pages || gHeap != heap || gObjects != objects || enabledLines() != lines)
      fprintf(stderr, "%s: pages %+lld heap %+lld objects %+d lines %+d\n", what, (long long)(wiredPages() - pages), (long long)(gHeap - heap),
              int(gObjects) - objects, int(enabledLines()) - int(lines));
    CHECK(wiredPages() == pages && gHeap == heap && gObjects == objects && enabledLines() == lines);
    CHECK(gRm.vms.empty() && gRm.parcels.empty() && gRm.cpus.empty() && !pagesOf(Owner::lent) && !pagesOf(Owner::shared));
    CHECK(reservedBytes == 0 && !rm.machines);
    eventually([] { return gHolds == 0; });
  }
};

// ------------------------------------------------------------------------------------------------------------------- the scenarios
static void notDescribed()
{
  gService = new PianoGunyah;
  CHECK(!gService->start(nullptr) && gSpis.empty() && gRm.seen.empty());
  gProperty = describe();
  gProperty->bytes.pop_back();
  CHECK(!gService->start(nullptr) && gSpis.empty());
  gProperty = describe();
  gApi = 2;
  CHECK(!gService->start(nullptr) && gSpis.empty());
  gApi = 1;
  gThreadFails = true;
  CHECK(!gService->start(nullptr));
  gSpis.clear();
  gSpiSlots = 1;
  CHECK(!gService->start(nullptr) && gRm.seen.empty() && wiredPages() == 0);
}

static void neverAnswered()
{
  gRm.skipReply = kVmGetVmid;
  gProperty = describe();
  gService = new PianoGunyah;
  CHECK(gService->start(nullptr));   // returns, whatever the RM does
  eventually([] { return gService->getRetainCount() == 1; });   // the connect thread finished
  CHECK(gRm.seen.size() == 1 && !rm.pending);
  Process p;
  CHECK(!gService->registered && p.open() == kIOReturnNotReady && !p.client);
  // Deliver the late answer ahead of the next reply to the very same RPC. Only the new sequence may satisfy it.
  {
    std::lock_guard<std::recursive_mutex> held(gRm.lock);
    gRm.skipReply = 0;
    gRm.post(kTypeReply, rm.seq, kVmGetVmid, {0, 0, 0, 0, 99, 0, 0, 0});
  }
  uint32_t id = 0;
  CHECK(rm.transact(kVmGetVmid, nullptr, 0, &id, sizeof id) == 0 && id == 3);
}

// Use the driver's real deadline. The process alarm also catches a regression to an indefinite wait.
static void timeout(uint32_t missing, bool stall = false)
{
  boot();
  const Books books;
  if (stall) gRm.stallTx = missing;
  else if (missing == kNotifyVmExited || missing == kNotifyVmStatus) gRm.skipNotice = missing;
  else gRm.skipReply = missing;
  Process p;
  CHECK(p.open() == 0);
  const uint64_t start = mach_absolute_time();
  if (missing == kMemLend || missing == kMemShare || missing == kVmStart) {
    CHECK(p.begin() == kIOReturnTimeout);
  } else {
    CHECK(p.begin() == 0);
    if (missing == kVmStop) CHECK(p.close() == kIOReturnTimeout);
    else CHECK(p.call(kPianoGunyahStop, {}) == kIOReturnTimeout);
  }
  const uint64_t elapsed = mach_absolute_time() - start;
  const uint64_t budget = uint64_t(kRmTimeoutMs) * kMillisecondScale;
  CHECK(elapsed >= budget && elapsed < 2 * budget);
  p.close();   // no second attempt to reclaim, even after a failed stop
  const uint32_t last = missing == kNotifyVmExited ? kVmStop : missing == kNotifyVmStatus ? kVmReset : missing;
  CHECK(gRm.seen.back() == last && !rm.pending && !rm.machines);
  CHECK(gHeap == books.heap && enabledLines() == books.lines);
  const bool shared = missing != kMemLend;
  CHECK(reservedBytes == 6 * MiB + (shared ? PIANO_GUNYAH_SHARED : 0));
  CHECK(keptShared->getRetainCount() == (shared ? 2 : 1));
  CHECK(wiredPages() == books.pages + int64_t(6 * MiB >> page_shift));
  // Even if the RM acted on a reclaim, the missing reply means the host cannot free those pages.
  CHECK(pagesOf(Owner::lent) == (missing == kMemReclaim ? 0 : int64_t(6 * MiB >> page_shift)));
  CHECK(pagesOf(Owner::shared) == (shared ? int64_t(PIANO_GUNYAH_SHARED >> page_shift) : 0));
  uint32_t id = 0;
  CHECK(rm.transact(kVmGetVmid, nullptr, 0, &id, sizeof id) == 0 && id == 3);
}

static void stalledVcpu()
{
  boot();
  const Books books;
  Process p;
  CHECK(p.open() == 0 && p.begin() == 0);
  gRm.stallCpu = true;
  std::thread cpu([&] { CHECK(p.call(kPianoGunyahRun, {0, 0}, 4) == 0); });
  eventually([] { return gRm.cpuWaiting.load(); });
  CHECK(p.client->clientClose() == kIOReturnTimeout);
  CHECK(p.client->getRetainCount() == 2 && rm.machines);
  p.client->release();   // only the deferred cleanup keeps it alive
  gRm.stallCpu = false;
  cpu.join();
  p.client = nullptr;
  CHECK(!rm.machines && gObjects == books.objects && gHeap == books.heap && enabledLines() == books.lines);
  CHECK(gRm.seen.back() == kVmStart && reservedBytes == 6 * MiB + PIANO_GUNYAH_SHARED);
  CHECK(pagesOf(Owner::lent) == int64_t(6 * MiB >> page_shift) && pagesOf(Owner::shared) == int64_t(PIANO_GUNYAH_SHARED >> page_shift));
  CHECK(keptShared->getRetainCount() == 2);
}

static void twentyCycles(bool killed)
{
  boot();
  const Books books;
  for (int cycle = 0; cycle < 20; ++cycle) {
    Process p;
    gRm.idle = cycle % 4 == 3;   // a guest that sleeps and that only the close wakes
    CHECK(p.open() == 0 && p.begin((cycle % 5 + 1) * 6 * MiB) == 0);
    CHECK(pagesOf(Owner::lent) == int64_t((cycle % 5 + 1) * 6 * MiB >> page_shift) && pagesOf(Owner::shared) == int64_t(PIANO_GUNYAH_SHARED >> page_shift));
    p.run();
    CHECK(p.call(kPianoGunyahRing, {0x41}) == 0 && p.call(kPianoGunyahRing, {0x99}) == kIOReturnNotFound);
    if (cycle % 3) eventually([&] { return p.live == gRm.vcpus && (gRm.idle || p.loops > 40); });
    if (killed) {
      p.kill();
    } else {
      CHECK(p.call(kPianoGunyahStop, {}) == 0);
      p.join();
      CHECK(p.call(kPianoGunyahStop, {}) == 0 && p.call(kPianoGunyahRing, {0x41}) == 0);
      CHECK(p.call(kPianoGunyahCreate, {2 * MiB, 2 * MiB}) == kIOReturnNotReady);   // one connection, one machine
      p.close();
    }
    books.balance("cycle");
  }
  CHECK(gRm.bells == 20 && gHoldsEver > 0 && gSpis.size() == 2 + gRm.vcpus);   // the lines of the first machine serve all others
}

// The k-th request of a machine's life goes wrong. What the RM may still hold stays wired; nothing else does, and the next machine runs.
static void brokenRequest(unsigned at, Fail how)
{
  boot();
  const Books books;
  gRm.failAt = gRm.requests + at;
  gRm.how = how;
  Process p;
  CHECK(p.open() == 0);
  if (p.begin() == 0) {
    p.run();
    eventually([&] { return p.loops > 20 || p.live == 0 || gRm.vcpus > p.live; });
  }
  p.kill();
  const uint32_t message = gRm.seen.size() > 1 + at ? gRm.seen[1 + at] : 0;
  const int64_t kept = wiredPages() - books.pages, theirs = pagesOf(Owner::lent) + pagesOf(Owner::shared);
  CHECK(kept >= 0 && kept <= int64_t((6 * MiB + PIANO_GUNYAH_SHARED) >> page_shift) && kept + int64_t(PIANO_GUNYAH_SHARED >> page_shift) >= theirs);
  const bool mayKeep = message == kVmReset || (message == kVmConfigImage && how == Fail::lose) || message == kMemReclaim || (message == kVmStop && how == Fail::unsent) || (message == kVmStart && how == Fail::lose) ||
                       ((message == kMemLend || message == kMemShare) && how == Fail::lose);
  if (!mayKeep) CHECK(kept == 0 && theirs == 0 && reservedBytes == 0);
  CHECK(gHeap == books.heap && enabledLines() == books.lines && !rm.machines);
  gRm.failAt = ~0u;
  const int64_t pages = wiredPages();
  const uint64_t counted = reservedBytes;
  Process next;
  CHECK(next.open() == 0 && next.begin() == 0);
  next.run();
  eventually([&] { return next.loops > 20; });
  next.kill();
  CHECK(reservedBytes == counted && wiredPages() == pages && gHeap == books.heap && enabledLines() == books.lines);
}

static void brokenAllocations()
{
  boot();
  const Books books;
  unsigned failures = 0;
  for (int k = 0;; ++k) {
    gAllocations = 0;
    gAllocationsLeft = k;
    Process p;
    const IOReturn rc = p.open() ? kIOReturnNoMemory : p.begin(4 * MiB);
    failures += rc != 0;
    const bool reached = gAllocations > k;
    gAllocationsLeft = -1;
    p.close();
    books.balance("allocation");
    if (!reached) break;
  }
  CHECK(failures >= 6);
  // No interrupt line for a vCPU.
  gSpiSlots = 3;
  gSpis.erase(702);
  for (Line &l : rm.lines) l.intid = 0;
  for (uint32_t id = 700; id < 704; ++id) gSpis.erase(id);
  Process p;
  CHECK(p.open() == 0 && p.begin() == kIOReturnNoInterrupt);
  p.close();
  books.balance("line");
}

static void bounds()
{
  boot();
  const Books books;
  Process p;
  CHECK(p.open(nullptr) == kIOReturnNotPrivileged);
  CHECK(p.open() == 0);
  uint64_t out[4];
  CHECK(p.call(kPianoGunyahStart, {0, 0}, 1, out) == kIOReturnNotReady && p.load(0, 1) == kIOReturnNotReady);
  CHECK(p.call(kPianoGunyahRun, {0, 0}, 4, out) == kIOReturnBadArgument && p.call(kPianoGunyahMethods, {}) == kIOReturnBadArgument);
  CHECK(p.call(kPianoGunyahCreate, {2 * MiB}) == kIOReturnBadArgument);
  for (uint64_t bytes : {uint64_t(0), MiB, 2 * MiB + 1, ~0ull})
    CHECK(p.call(kPianoGunyahCreate, {bytes, 4 * MiB}) == kIOReturnBadArgument && p.call(kPianoGunyahCreate, {2 * MiB, bytes}) == kIOReturnBadArgument);
  CHECK(p.call(kPianoGunyahCreate, {62 * MiB, 4 * MiB}) == kIOReturnNoResources);   // together more than half of memory
  CHECK(p.call(kPianoGunyahCreate, {~0ull << 21, 4 * MiB}) == kIOReturnNoResources && p.call(kPianoGunyahCreate, {4 * MiB, ~0ull << 21}) == kIOReturnNoResources);
  CHECK(wiredPages() == books.pages && gHeap == books.heap && !reservedBytes);
  CHECK(p.call(kPianoGunyahCreate, {60 * MiB, 4 * MiB}) == 0 && p.call(kPianoGunyahCreate, {2 * MiB, 2 * MiB}) == kIOReturnBusy);
  Process second;
  CHECK(second.open() == 0 && second.call(kPianoGunyahCreate, {2 * MiB, 2 * MiB}) == kIOReturnNoResources);
  second.close();
  CHECK(p.load(60 * MiB - 5, 5) == 0 && p.load(60 * MiB - 5, 6) == kIOReturnBadArgument && p.load(~0ull, 2) == kIOReturnBadArgument);
  CHECK(p.call(kPianoGunyahStart, {60 * MiB - 4096, 4097}, 1, out) == kIOReturnBadArgument);
  p.close();
  Process third;
  CHECK(third.open() == 0 && third.call(kPianoGunyahCreate, {2 * MiB, 4 * MiB}) == 0 && third.call(kPianoGunyahStart, {~0ull, 2}, 1, out) == kIOReturnBadArgument);
  third.close();
  books.balance("bounds");
}

static void malformedResources()
{
  boot();
  const Books books;
  const auto reject = [&](auto change, IOReturn error) {
    gRm.secondResources = change;
    Process p;
    CHECK(p.open() == 0 && p.begin() == error);
    CHECK(gSpis.size() == books.lines);   // no vCPU interrupt attached, even temporarily
    p.close();
    books.balance("second resources reply");
  };
  for (uint32_t count : {17u, 7u, 5u})
    reject([count](auto &data) { memcpy(data.data(), &count, sizeof count); }, kIOReturnOverrun);
  reject([](auto &data) { data.push_back(0); }, kIOReturnOverrun);
  reject([](auto &data) { data.pop_back(); }, kIOReturnIPCError);
}

// 64 KiB pieces with a gap after each: more runs than one request holds, so the parcel takes appends.
static void fragmented()
{
  boot();
  std::vector<uint64_t> gaps;
  gLargest = 64 << 10;
  {
    std::lock_guard<std::mutex> held(gPhysical);
    for (uint64_t i = 0; i < kPages; i += 8)
      if (gPages[i].owner == Owner::free) {
        gPages[i].owner = Owner::host;
        gaps.push_back(i);
      }
  }
  const Books books;
  for (Fail how : {Fail::none, Fail::refuse, Fail::lose}) {
    gRm.how = how;
    gRm.failAt = how == Fail::none ? ~0u : gRm.requests + 2;   // the first append
    Process p;
    CHECK(p.open() == 0);
    const IOReturn rc = p.begin(40 * MiB);
    CHECK((rc == 0) == (how == Fail::none) && gRm.longest == (how == Fail::refuse ? gRm.longest : 640));
    p.kill();
    books.balance("fragmented");
  }
  gRm.failAt = ~0u;
  gLargest = 32 << 10;
  Process p;
  CHECK(p.open() == 0 && p.begin(40 * MiB) == kIOReturnNoMemory);
  p.close();
  books.balance("too fragmented");
}

static void sleepAndWake()
{
  boot();
  const Books books;
  Process p;
  CHECK(p.open() == 0 && p.begin() == 0);
  p.run();
  eventually([&] { return p.loops > 40; });
  gService->setPowerState(pianopower::kOff, nullptr);
  CHECK(enabledLines() == 0);
  eventually([] { return gHolds == 0; });
  const unsigned stands = p.loops;
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  gService->setPowerState(pianopower::kOn, nullptr);   // what came meanwhile was pending
  CHECK(enabledLines() == books.lines + gRm.vcpus);
  eventually([&] { return p.loops > stands + 200; });
  gService->setPowerState(pianopower::kOff, nullptr);
  gService->setPowerState(pianopower::kOn, nullptr);
  p.kill();
  books.balance("sleep");
}

// Pages that a process still maps are not freed and not given to the next machine.
static void stillMapped()
{
  boot();
  const Books books;
  Process p;
  IOOptionBits options = 0;
  IOMemoryDescriptor *map = nullptr, *other = nullptr;
  CHECK(p.open() == 0 && p.client->clientMemoryForType(kPianoGunyahMemoryShared, &options, &map) == kIOReturnNotReady && !map);
  CHECK(p.client->clientMemoryForType(1, &options, &map) == kIOReturnBadArgument);
  CHECK(p.begin() == 0 && p.client->clientMemoryForType(kPianoGunyahMemoryShared, &options, &map) == 0 && map == keptShared);
  memset(static_cast<IOBufferMemoryDescriptor *>(map)->getBytesNoCopy(), 0xee, 16);
  p.kill();
  Process q;
  CHECK(q.open() == 0 && q.begin() == 0 && q.client->clientMemoryForType(kPianoGunyahMemoryShared, &options, &other) == 0);
  CHECK(other != map);
  q.kill();
  other->release();
  map->release();
  books.balance("mapped");
  Process r;
  CHECK(r.open() == 0 && r.begin() == 0 && r.client->clientMemoryForType(kPianoGunyahMemoryShared, &options, &map) == 0 && map == keptShared);
  CHECK(!static_cast<uint8_t *>(static_cast<IOBufferMemoryDescriptor *>(map)->getBytesNoCopy())[0]);   // nothing of the last guest
  map->release();
  r.close();
  books.balance("kept");
}

static void twoAtOnce()
{
  boot();
  const Books books;
  Process a, b, c;
  uint64_t out[4];
  CHECK(a.open() == 0 && a.begin() == 0);
  a.run();
  eventually([&] { return a.loops > 20; });
  CHECK(a.call(kPianoGunyahRun, {4, 0}, 4, out) == kIOReturnBadArgument);
  // The RM names its lines by machine; this one names the same, and they are taken.
  CHECK(b.open() == 0 && b.begin() == kIOReturnNoInterrupt);
  CHECK(c.open() == 0 && c.call(kPianoGunyahCreate, {2 * MiB, 4 * MiB}) == 0);
  const unsigned before = a.loops;
  b.close();
  c.close();
  eventually([&] { return a.loops > before + 20; });
  a.kill();
  books.balance("two");
}

static void guestLeaves()
{
  boot();
  const Books books;
  gRm.guestExits = true;
  for (int i = 0; i < 5; ++i) {
    Process p;
    CHECK(p.open() == 0 && p.begin() == 0);
    p.run();
    p.join();   // every vCPU says so by itself
    p.close();
    books.balance("exit");
  }
}

int main(int argc, char **argv)
{
  gTalk = argc > 2;
  std::vector<std::pair<std::string, std::function<void()>>> all = {
      {"not-described", notDescribed}, {"never-answered", neverAnswered}, {"20-cycles", [] { twentyCycles(false); }},
      {"silent-lend", [] { timeout(kMemLend); }}, {"silent-share", [] { timeout(kMemShare); }},
      {"silent-start", [] { timeout(kVmStart); }}, {"silent-stop", [] { timeout(kVmStop); }},
      {"missing-exit", [] { timeout(kNotifyVmExited); }}, {"missing-reset", [] { timeout(kNotifyVmStatus); }},
      {"silent-reclaim", [] { timeout(kMemReclaim); }}, {"stalled-tx", [] { timeout(kMemLend, true); }},
      {"stalled-vcpu", stalledVcpu},
      {"20-kills", [] { twentyCycles(true); }}, {"allocations", brokenAllocations}, {"bounds", bounds}, {"fragmented", fragmented},
      {"malformed-resources", malformedResources}, {"sleep", sleepAndWake}, {"still-mapped", stillMapped}, {"two", twoAtOnce},
      {"guest-exits", guestLeaves}};
  for (Fail how : {Fail::refuse, Fail::lose, Fail::unsent})
    for (unsigned at = 0; at < 13; ++at)
      all.push_back({std::string(how == Fail::refuse ? "refused-" : how == Fail::lose ? "lost-" : "unsent-") + std::to_string(at),
                     [=] { brokenRequest(at, how); }});
  std::map<pid_t, std::string> running;
  unsigned bad = 0, count = 0;
  const auto reap = [&] {
    int status;
    const pid_t pid = wait(&status);
    if (status) {
      ++bad;
      fprintf(stderr, "FAILED %s: status 0x%x\n", running[pid].c_str(), status);
    }
    running.erase(pid);
  };
  for (const auto &[name, body] : all) {
    if (argc > 1) {   // one by name, in this process: for a debugger or the thread sanitizer
      if (name != argv[1]) continue;
      body();
      printf("gunyah_host: %s passed\n", name.c_str());
      fflush(stdout);
      _exit(0);
    }
    ++count;
    if (running.size() >= 10) reap();
    const pid_t pid = fork();
    if (!pid) {
      alarm(20);
      body();
      _exit(0);
    }
    running[pid] = name;
  }
  while (!running.empty()) reap();
  printf("gunyah_host: %u scenarios, %u failed\n", count, bad);
  return bad || !count;
}
