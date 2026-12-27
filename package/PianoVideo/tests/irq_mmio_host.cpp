// SPDX-License-Identifier: BSD-2-Clause-Patent
// irq_mmio_host.py builds the real attach, ISR, distributor retirement and worker wait against this fake platform.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <vector>

static unsigned failures;
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::printf("FAIL line %d: %s\n", __LINE__, #__VA_ARGS__); ++failures; } } while (0)
#include <SessionPeer.h>

namespace {
constexpr uint64_t cpu = kIris + 0xa0000, wrapper = kIris + 0xb0000;
constexpr uint64_t clear = cpu + 0x1c, status = wrapper + 0xc, mask = wrapper + 0x10;
constexpr uint32_t intid = 206;
struct Access {
  char op;
  uint64_t pa;
  uint32_t value;
  bool operator==(const Access &) const = default;
};
struct Map {
  uint64_t pa;
  uintptr_t va;
  unsigned size;
};
struct Platform {
  std::array<Map,2> maps{{{cpu,0x1000000,4096},{wrapper,0x2000000,4096}}};
  uint64_t missing = 0, clock = 0;
  uint32_t maskValue = 0x7f, statusValue = 0;
  bool enabled = true, refuse = false, distributorEnabled = false;
  unsigned outside = 0, entries = 0, fullTimeouts = 0, mapsRequested = 0;
  std::vector<Access> accesses;
  std::vector<uint32_t> polls;
  std::string events, log;
  void (*handler)(void *) = nullptr;
  void *context = nullptr;
  bool duringWait = false;

  uintptr_t map(uint64_t pa, uint32_t bytes) {
    ++mapsRequested;
    for (const auto &m : maps) if (m.pa==pa && m.size==bytes && pa!=missing) return m.va;
    return 0;
  }
  uint64_t physical(uintptr_t va) {
    for (const auto &m : maps) {
      if (va < m.va || va-m.va >= 0x1000000) continue;
      const auto offset = va-m.va;
      if (offset+4 > m.size || (offset & 3) || missing==m.pa) ++outside;
      return m.pa+offset;
    }
    ++outside;
    return UINT64_MAX;
  }
  void fire(uint32_t bits) {
    CHECK(distributorEnabled && handler);
    if (!handler || !distributorEnabled) return;
    ++entries;
    statusValue = bits;
    handler(context);
    events += 'E';  // ArmCpu EOI after the primary handler returns
  }
} hw;

uintptr_t pageVa(uint64_t pa) { return hw.map(pa & ~0xfffull, 4096); }
uint32_t rd32(uintptr_t va) {
  const auto pa = hw.physical(va);
  const uint32_t value = pa==mask ? hw.maskValue : pa==status ? hw.statusValue : 0;
  hw.accesses.push_back({'R',pa,value});
  hw.events += 'R';
  return value;
}
void wr32(uintptr_t va, uint32_t value) {
  const auto pa = hw.physical(va);
  hw.accesses.push_back({'W',pa,value});
  hw.events += 'W';
  if (pa==mask && !hw.refuse) hw.maskValue=value;
  if (pa==clear && value==1) hw.statusValue &= ~4u;
}
void dsb() { hw.events += 'B'; }
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess=0;
int armcpu_spi_attach(uint32_t id, bool edge, void (*handler)(void *), void *context, uint32_t *rb, uint64_t *router) {
  CHECK(id==intid && !edge);
  hw.handler=handler; hw.context=context; hw.distributorEnabled=true;
  *rb=0xa003; *router=0;
  return 0;
}
int armcpu_spi_mask(uint32_t id, bool masked) {
  hw.accesses.push_back({'M',id,masked});
  hw.events += 'M';
  hw.distributorEnabled=!masked;
  return 0;
}
uint64_t armcpu_spi_count(uint32_t id) { CHECK(id==intid); return hw.entries; }
uint64_t mach_absolute_time() { return hw.clock; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks) { *ticks=ns; }
void bump(volatile uint64_t &count) { __atomic_add_fetch(&count, 1, __ATOMIC_RELAXED); }
// The per-worker miss slots (video multi-session): one host worker, one thread identity; the core-op lock is never taken here.
using thread_t = void *;
thread_t current_thread() { static char self; return &self; }
void *gNativeOpLock = nullptr;
unsigned gNativeOpYield = 0;
void IOLockLock(void *) {}
void IOLockUnlock(void *) {}
void nativeOpLock() { IOLockLock(gNativeOpLock); }   // no system sleep here: core_restart_host.cpp has it
uint32_t bootArg(const char *name, uint32_t) { CHECK(!std::strcmp(name,"piano-video-irq")); return hw.enabled; }
void IOSleep(uint32_t ms) { hw.polls.push_back(ms); hw.clock+=uint64_t(ms)*1000000; }
void note(const char *fmt, ...) {
  char buffer[512];
  va_list args;
  va_start(args,fmt);
  vsnprintf(buffer,sizeof(buffer),fmt,args);
  va_end(args);
  hw.log += buffer;
}
}  // namespace

namespace pianoirq {
namespace {
#include "spi.inc"
struct Waiter {
  uint32_t gen=0;
  uint32_t now() const { return gen; }
  void kick() { ++gen; hw.events+='K'; }
  bool wait(uint32_t seen, uint32_t ms) {
    if (hw.duringWait) { hw.duringWait=false; hw.fire(4); }
    if (gen!=seen) return true;
    ++hw.fullTimeouts;
    hw.clock+=uint64_t(ms)*1000000;
    return false;
  }
};
}
}
namespace {
struct KernelHw {
  void sleepMs(uint32_t ms) { IOSleep(ms); }
#include "iris.inc"
} gHw;
#include "worker.inc"

// The same cases can run on video4, whose entry point took just (seen, ms).
template<class Wait> bool step(Wait wait, uint32_t seen, bool awaiting) {
  if constexpr (std::is_invocable_v<Wait,uint32_t,uint32_t,bool>) return wait(seen,10,awaiting);
  else return wait(seen,10);
}
bool workerWait(bool awaiting=true) { return step(piano_video_native_wait,piano_video_native_arm(),awaiting); }
void reset() { hw=Platform{}; gHw=KernelHw{}; }
void pollSteps() {
  const auto start=hw.clock;
  const unsigned before=hw.fullTimeouts;
  for (unsigned i=0;i<4;++i) CHECK(!workerWait());
  CHECK(hw.polls==std::vector<uint32_t>({1,1,1,1}));
  CHECK(hw.clock-start==4000000 && hw.fullTimeouts==before);
}
void addresses() {
  reset();
  gHw.attachIrq();
  CHECK(hw.accesses==std::vector<Access>({{'R',mask,0x7f},{'W',mask,0x73},{'R',mask,0x73}}));
  CHECK(hw.log.empty());  // The access trace above proves the unmask.
  CHECK(gHw.irqLive(gHw.missSlot()));
  hw.accesses.clear();
  hw.fire(4);
  CHECK(hw.accesses==std::vector<Access>({{'R',status,4},{'W',clear,1}}));
  CHECK(hw.outside==0);
}
void fallback() {
  for (const auto page : {cpu,wrapper}) {
    reset(); hw.missing=page;
    gHw.attachIrq();
    CHECK(!gHw.irqLive(gHw.missSlot()) && !hw.handler && hw.accesses.empty() && hw.outside==0);
    CHECK(hw.log.find("the IRIS CPU_CS/WRAPPER pages do not map: the HFI waits poll")!=std::string::npos);
    pollSteps();
  }
  reset(); hw.enabled=false;
  gHw.attachIrq();
  CHECK(!gHw.irqLive(gHw.missSlot()) && !hw.mapsRequested && hw.accesses.empty());
  pollSteps();
  reset(); hw.refuse=true;
  gHw.attachIrq();
  CHECK(!gHw.irqLive(gHw.missSlot()) && !hw.handler && hw.outside==0);
  CHECK(hw.log.find("intr-mask 0000007f -> 0000007f")!=std::string::npos);
  pollSteps();
}
void deadLine() {
  reset(); gHw.attachIrq();
  for (unsigned i=0;i<40;++i) CHECK(!workerWait(false));  // a quiet guest, no HFI response due
  CHECK(gHw.irqLive(gHw.missSlot()) && gHw.missSlot().guard.total==0);
  for (unsigned i=1;i<=3;++i) {  // three awaiting waits in a row, nothing waking them: the worker's own line dies
    auto start=hw.clock;
    CHECK(!workerWait());
    CHECK(hw.clock-start==10000000 && gHw.missSlot().guard.run==i);
  }
  CHECK(!gHw.irqLive(gHw.missSlot()) && hw.log.find("3 HFI waits in a row ran out their budget")!=std::string::npos);
  pollSteps();
  CHECK(gHw.missSlot().guard.total==3);
  reset(); gHw.attachIrq();
  CHECK(!workerWait());
  const auto seen=piano_video_native_arm();
  piano_video_native_wake();  // wire traffic alone cannot establish that the line is live; the wake starts the run over
  CHECK(step(piano_video_native_wait,seen,false) && gHw.irqLive(gHw.missSlot()) && gHw.missSlot().guard.run==0);
  reset(); gHw.attachIrq();
  CHECK(!workerWait() && !workerWait());
  hw.fire(4);  // a late response before the next arm breaks the previous miss run
  CHECK(!workerWait() && gHw.irqLive(gHw.missSlot()) && gHw.missSlot().guard.run==1);
}
struct PumpPeer : Peer {
  struct : TestHw {
    uint32_t videoIrqWatchdog() const { return gHw.videoIrqWatchdog(); }
  } hw;
};
void service() {
  reset(); gHw.attachIrq();
  for (unsigned frame=0;frame<60;++frame) {
    const uint32_t armed=piano_video_native_arm();
    hw.events.clear();
    if (frame%2) hw.duringWait=true;
    else hw.fire(4);  // completion during the pump, after arm
    const auto start=hw.clock;
    const bool woke=step(piano_video_native_wait,armed,true);
    const bool ordered=hw.events.find("RW")==0 && hw.events.find('B')<hw.events.find('K') &&
                       hw.events.ends_with("KE");
    CHECK(woke && ordered && hw.statusValue==0 && hw.clock==start);
    if (!woke || !ordered) break;
    hw.clock+=16666667;
  }
  CHECK(gHw.irqLive(gHw.missSlot()) && hw.entries==60 && gHw.waiter.now()==60 && !hw.fullTimeouts && !gHw.line.strays);
  for (const auto bits : {8u,12u}) {
    reset(); gHw.attachIrq();
    hw.accesses.clear();
    hw.fire(bits);
    std::vector<Access> expected{{'R',status,bits}};
    if (bits&4) expected.push_back({'W',clear,1});
    expected.push_back({'M',intid,1});   // nothing clears the watchdog bit: the line goes off
    CHECK(hw.accesses==expected && gHw.waiter.now()==1 && gHw.videoIrqWatchdog()==1);
    CHECK(!hw.distributorEnabled && !gHw.irqLive(gHw.missSlot()));
    hw.statusValue=0;
    PumpPeer p;
    Layout l;
    SelfTest<PumpPeer> session(p,l);
    session.deadline=p.hw.nowUs()+10000;
    CHECK(session.pump()==kErrWatchdog && session.r.error==kErrWatchdog);
  }
  reset(); gHw.attachIrq();
  for (unsigned i=0;i<2000;++i) hw.fire(0);
  CHECK(gHw.irqLive(gHw.missSlot()) && hw.distributorEnabled && gHw.waiter.now()==0);
  hw.accesses.clear();
  hw.fire(0);
  CHECK(hw.accesses==std::vector<Access>({{'R',status,0},{'M',intid,1}}));
  CHECK(!hw.distributorEnabled && !gHw.irqLive(gHw.missSlot()) && gHw.line.strays==2001 && gHw.waiter.now()==1);
  pollSteps();
}
// The interrupt's part of a controlled stop, and the line's return for the next core generation.
void restart() {
  reset(); gHw.attachIrq(1);
  hw.fire(8);   // the failed generation's watchdog
  CHECK(gHw.videoIrqWatchdog()==1);
  hw.accesses.clear();
  CHECK(gHw.irqStop());
  CHECK(hw.accesses==std::vector<Access>({{'M',intid,1}}) && !hw.distributorEnabled && !hw.clock);   // no core register
  const auto wakes=gHw.waiter.now();
  hw.handler(hw.context);   // an entry already taken from the distributor when the line was masked
  CHECK(hw.accesses.size()==1 && gHw.waiter.now()==wakes && gHw.irqGate.empty());
  pollSteps();
  gHw.attachIrq(1);   // the stopped generation cannot put it back, and its watchdog word stays until the next one is up
  CHECK(hw.accesses.size()==1 && gHw.videoIrqWatchdog()==1);
  hw.maskValue=0x7f;    // the new core's reset value
  hw.statusValue=0;
  gHw.attachIrq(2);
  CHECK(hw.accesses==std::vector<Access>({{'M',intid,1},{'R',mask,0x7f},{'W',mask,0x73},{'R',mask,0x73},{'M',intid,0}}));
  CHECK(!gHw.videoIrqWatchdog() && gHw.irqLive(gHw.missSlot()) && hw.distributorEnabled);
  gHw.attachIrq(2);
  CHECK(hw.accesses.size()==5);
  hw.fire(4);
  CHECK(gHw.waiter.now()==wakes+1 && !hw.statusValue);
  // A handler that does not leave: the stop hears of it after 100 ms, with the line masked.
  CHECK(gHw.irqGate.enter());
  const auto start=hw.clock;
  CHECK(!gHw.irqStop() && hw.clock-start==100000000 && !hw.distributorEnabled);
  gHw.irqGate.leave();
  // A line that was never attached (polled waits) has nothing to mask, before and after a restart.
  reset(); hw.enabled=false; gHw.attachIrq(1);
  CHECK(gHw.irqStop() && hw.accesses.empty());
  gHw.attachIrq(2);
  CHECK(hw.accesses.empty() && !gHw.irqLive(gHw.missSlot()));
  // The new core refuses the unmasking: the line stays off and the waits poll.
  reset(); gHw.attachIrq(1);
  CHECK(gHw.irqStop());
  hw.maskValue=0x7f; hw.refuse=true;
  gHw.attachIrq(2);
  CHECK(!hw.distributorEnabled && !gHw.irqLive(gHw.missSlot()));
  pollSteps();
}
}
int main() {
  for (auto [name,test] : {std::pair{"mapped register addresses", &addresses}, {"map, switch and mask fallback", &fallback},
                           {"dead-line worker waits", &deadLine}, {"ISR, watchdog, wake ordering and storm", &service},
                           {"controlled stop and the next generation", &restart}}) {
    const auto before=failures;
    test();
    std::printf("%s: %s\n",name,before==failures?"PASS":"FAIL");
  }
  return failures?1:0;
}
