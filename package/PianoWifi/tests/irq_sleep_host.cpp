// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of WifiIrq.h: the MSI receiver against a model of the DesignWare iMSI-RX and its level line, and the ladder's
// thread's sleep against a chip that writes a ring and then its MSI, from another thread. Those three (receiver, sleep, ladder)
// are the source's own tests (UPSTREAM: WifiIrq.h's entry), fitted to this driver's registers and vectors; the turns of an idle
// minute, the lost interrupt's recovery, the power loss against a running handler and the turn's deadlines are this driver's.
//   c++ -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../include
//     irq_sleep_host.cpp
#include "WifiIrq.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>

using namespace pianowifi;
static unsigned failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

constexpr uint64_t kPage = kMsixTargetAddr;

struct Controller {
  bool powered = true;
  uint32_t lo = 0, hi = 0, enable = 0, mask = 0, status = 0;
  mutable unsigned accesses = 0, unpowered = 0;
  unsigned toMemory = 0;

  uint32_t read(uint32_t off) const
  {
    ++accesses;
    if (!powered) ++unpowered;
    switch (off) {
    case kMsiRxAddrLo: return lo;
    case kMsiRxAddrHi: return hi;
    case kMsiRxIntrEnable(0): return enable;
    case kMsiRxIntrMask(0): return mask;
    case kMsiRxIntrStatus(0): return status;
    }
    CHECK(!"a register that is not the receiver's");
    return 0;
  }
  void write(uint32_t off, uint32_t v)
  {
    ++accesses;
    if (!powered) ++unpowered;
    switch (off) {
    case kMsiRxAddrLo: lo = v; return;
    case kMsiRxAddrHi: hi = v; return;
    case kMsiRxIntrEnable(0): enable = v; return;
    case kMsiRxIntrMask(0): mask = v; return;
    case kMsiRxIntrStatus(0): status &= ~v; return;
    }
    CHECK(!"a register that is not the receiver's");
  }
  void msi(uint64_t address, uint32_t vector)
  {
    if (address != (uint64_t(hi) << 32 | lo) || !(enable & 1u << vector)) ++toMemory;
    else status |= 1u << vector;
  }
  bool line() const { return (status & enable & ~mask) != 0; }
};
struct Io {
  Controller &c;
  uint32_t read(uint32_t off) const { return c.read(off); }
  void write(uint32_t off, uint32_t v) const { c.write(off, v); }
};

static void receiver()
{
  Controller c;
  const Io io{c};
  c.status = 1u << 9;   // left by the boot loader
  c.mask = ~0u;
  MsiReceiver r;
  CHECK(!r.take(io) && c.accesses == 0);   // closed: a stray entry reads nothing
  r.start(io, kPage);
  CHECK(r.open && !c.line());

  c.msi(kPage, kMsixVecDp);
  CHECK(c.line() && !c.toMemory);
  CHECK(r.take(io) == 1u << kMsixVecDp && !c.line());
  CHECK(!r.take(io) && r.taken == 1);      // the line's last level seen again: nothing latched, nothing counted
  // a flood while the thread is at work: no further interrupt, and one as soon as it is done
  for (unsigned i = 0; i < 1000; ++i) {
    c.msi(kPage, i % 2 ? kMsixVecDp : kMsixVecCe);
    CHECK(!c.line());
  }
  r.arm(io);
  CHECK(c.line());
  CHECK(r.take(io) == (1u << kMsixVecDp | 1u << kMsixVecCe) && !c.line());
  CHECK(r.taken == 2);
  r.arm(io);
  CHECK(!c.line());
  const unsigned before = c.accesses;
  r.arm(io);
  CHECK(c.accesses == before);             // no interrupt since: a sleep costs no register access
  for (uint32_t vector : {0u, 1u, 2u}) {   // BHI and MHI's two event rings
    c.msi(kPage, vector);
    CHECK(r.take(io) == 1u << vector);
    r.arm(io);
  }
  CHECK(r.taken == 5);

  // the radio goes off with an MSI on its way: the line is down, and nothing touches the controller any more
  c.msi(kPage, kMsixVecCe);
  r.stop(io);
  CHECK(!r.open && !c.line());
  c.powered = false;
  r.arm(io);
  r.stop(io);
  CHECK(!r.take(io) && c.unpowered == 0);
  // and comes back, at another address, with whatever the controller held
  c = Controller{};
  c.status = ~0u;
  r.start(io, kPage + 0x1000);
  CHECK(!c.line());
  c.msi(kPage + 0x1000, kMsixVecBhi);
  CHECK(c.line() && r.take(io) == 1u);
}

// The sleep, call by call.
struct Script {
  bool wasKicked = false, onLine = true, kick = false;
  uint64_t count = 0;
  std::function<bool()> ring = [] { return false; };
  mutable unsigned armed = 0, waited = 0;
  mutable uint32_t waitedMs = 0;
  bool kicked() const { return wasKicked; }
  bool entries() const { return ring(); }
  void arm() const { ++armed; }
  bool wait(uint32_t ms) const { return ++waited, waitedMs = ms, kick; }
  bool live() const { return onLine; }
  uint64_t interrupts() const { return count; }
};

static void sleep()
{
  SleepWatch w;
  Script p;
  p.wasKicked = true;
  CHECK(sleepForWork(w, p, 1000) == Slept::no && !p.waited && !p.armed);   // the receiver stays masked: another turn comes
  p.wasKicked = false;
  p.ring = [] { return true; };
  CHECK(sleepForWork(w, p, 1000) == Slept::no && !p.waited && !p.armed);
  p.ring = [&] { return p.armed != 0; };                                  // written while the receiver was masked
  CHECK(sleepForWork(w, p, 1000) == Slept::no && !p.waited && p.armed == 1);
  p.ring = [] { return false; };
  CHECK(sleepForWork(w, p, ~0u) == Slept::clock && p.waitedMs == kSleepMaxMs && !w.lost);
  CHECK(sleepForWork(w, p, 2) == Slept::clock && p.waitedMs == 2);
  p.kick = true;
  CHECK(sleepForWork(w, p, 1000) == Slept::kick);
  p.count = 1;
  CHECK(sleepForWork(w, p, 1000) == Slept::interrupt);

  // entries that nobody announced: the sleeps get short, and long again with the next interrupt
  p.kick = false;
  p.ring = [&] { return p.waited % 2 == 0; };   // empty before the sleep, not after it
  p.waited = 1;
  CHECK(sleepForWork(w, p, 1000) == Slept::lost && w.lost == 1);
  p.waited = 1;
  CHECK(sleepForWork(w, p, 1000) == Slept::lost && p.waitedMs == kSleepLostMs && w.inARow == 2);
  p.waited = 1;
  CHECK(sleepForWork(w, p, 2) == Slept::clock && w.lost == 2);            // too short to say
  p.ring = [] { return false; };
  p.count = 2;
  CHECK(sleepForWork(w, p, 1000) == Slept::interrupt && !w.inARow);
  CHECK(sleepForWork(w, p, 1000) == Slept::clock && p.waitedMs == kSleepMaxMs && w.lost == 2);
  p.onLine = false;                                                      // no line at all
  CHECK(sleepForWork(w, p, 1000) == Slept::clock && p.waitedMs == kSleepLostMs);
}

// A chip and the thread, for real: every entry is taken, by interrupts alone (a wait never runs out).
static void ladder()
{
  Controller c;
  const Io io{c};
  MsiReceiver r;
  std::mutex irq, m;
  std::condition_variable cv;
  std::atomic<uint32_t> head{0};
  uint32_t gen = 0;
  uint32_t tail = 0;
  r.start(io, kPage);
  auto interrupt = [&] {   // under irq
    if (!c.line()) return;
    if (!r.take(io)) return;
    std::lock_guard g(m);
    ++gen;
    cv.notify_all();
  };
  constexpr uint32_t kEntries = 200000;
  std::thread chip([&] {
    for (uint32_t i = 0; i < kEntries; ++i) {
      head.store(i + 1, std::memory_order_release);
      {
        std::lock_guard g(irq);
        c.msi(kPage, kMsixVecDp);
        interrupt();
      }
      if (i % 500 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
  });
  struct Port {
    uint32_t seen;
    std::function<bool()> ring;
    std::function<void()> unmask;
    std::mutex &m;
    std::condition_variable &cv;
    uint32_t &gen;
    MsiReceiver &r;
    std::mutex &irq;
    bool kicked() const { std::lock_guard g(m); return gen != seen; }
    bool entries() const { return ring(); }
    void arm() const { unmask(); }
    bool wait(uint32_t) const
    {
      std::unique_lock g(m);
      return cv.wait_for(g, std::chrono::seconds(5), [&] { return gen != seen; });
    }
    bool live() const { return true; }
    uint64_t interrupts() const { std::lock_guard g(irq); return r.taken; }
  };
  SleepWatch w;
  unsigned sleeps = 0, clocks = 0;
  while (tail != kEntries) {
    uint32_t seen;
    { std::lock_guard g(m); seen = gen; }
    tail = head.load(std::memory_order_acquire);
    if (tail == kEntries) break;
    const Port port{seen, [&] { return head.load(std::memory_order_acquire) != tail; },
                    [&] { std::lock_guard g(irq); r.arm(io); interrupt(); }, m, cv, gen, r, irq};
    const Slept slept = sleepForWork(w, port, kSleepMaxMs);
    sleeps += slept != Slept::no;
    clocks += slept == Slept::clock || slept == Slept::lost;
  }
  chip.join();
  CHECK(tail == kEntries && !clocks && !w.lost && !c.toMemory);
  CHECK(sleeps > 0 && r.taken < kEntries / 10);   // a burst costs one interrupt, not one an entry
}

// An idle minute in simulated time: the thread turns once after every sleep. `beatMs`: the chip writes an entry and its MSI this
// often (0 never); `mute`: from then on the MSIs are lost. Returns the turns.
struct Minute {
  unsigned turns = 0, clocks = 0, maxHeldMs = 0;
  SleepWatch watch;
};
static Minute minute(unsigned beatMs, uint64_t mute, uint64_t unmute, bool line = true)
{
  Minute m;
  uint64_t now = 0, next = beatMs ? beatMs : ~0ull, written = 0;
  uint32_t head = 0, tail = 0;
  uint64_t taken = 0;
  struct Port {
    std::function<bool()> ring;
    std::function<bool(uint32_t)> sleep;
    uint64_t &taken;
    bool onLine;
    bool kicked() const { return false; }
    bool entries() const { return ring(); }
    void arm() const {}
    bool wait(uint32_t ms) const { return sleep(ms); }
    bool live() const { return onLine; }
    uint64_t interrupts() const { return taken; }
  };
  const Port port{[&] { return head != tail; },
                  [&](uint32_t ms) {
                    const uint64_t end = now + ms;
                    while (next <= end) {
                      now = next;
                      next += beatMs;
                      if (head == tail) written = now;
                      ++head;
                      if (line && !(now >= mute && now < unmute)) {
                        ++taken;
                        return true;
                      }
                    }
                    now = end;
                    return false;
                  },
                  taken, line};
  while (now < 60000) {
    ++m.turns;
    if (head != tail && now - written > m.maxHeldMs) m.maxHeldMs = unsigned(now - written);
    tail = head;
    const Slept slept = sleepForWork(m.watch, port, kSleepMaxMs);
    m.clocks += slept == Slept::clock || slept == Slept::lost;
  }
  return m;
}

static void idleMinute()
{
  const Minute quiet = minute(0, ~0ull, ~0ull);
  CHECK(quiet.turns == 60 && quiet.clocks == 60 && !quiet.watch.lost);   // the 50 ms slice took 1200
  const Minute beat = minute(1500, ~0ull, ~0ull);                        // the firmware's answers and some broadcast
  CHECK(beat.turns <= 120 && beat.maxHeldMs == 0 && !beat.watch.lost);
  // the MSIs stop for 20 s under a frame every 7 ms: the first is held for one sleep, the rest for a short one, and the count
  // of the run ends with the interrupt that comes again
  const Minute lost = minute(7, 20000, 40000);
  CHECK(lost.watch.lost > 3 && lost.watch.inARow == 0 && lost.maxHeldMs <= kSleepMaxMs);
  CHECK(minute(7, 0, ~0ull).maxHeldMs <= kSleepMaxMs);
  const Minute dead = minute(7, ~0ull, ~0ull, false);   // no line at all: never longer than the short sleep
  CHECK(dead.maxHeldMs <= kSleepLostMs);
}

// The radio powered down while the handler runs on another CPU, again and again: no access after the power is gone, and the
// next pass's interrupts arrive.
static void powerLoss()
{
  Controller c;
  const Io io{c};
  MsiReceiver r;
  std::mutex irq;
  std::atomic<bool> stop{false};
  std::thread handler([&] {
    while (!stop.load(std::memory_order_acquire)) {
      std::lock_guard g(irq);
      if (c.powered) c.msi(kPage, kMsixVecCe);
      (void)r.take(io);   // also a late entry, after the stop
    }
  });
  unsigned late = 0;
  for (unsigned pass = 0; pass < 2000; ++pass) {
    { std::lock_guard g(irq); late += c.unpowered; c = Controller{}; r.start(io, kPage); }
    if (pass % 16 == 0) std::this_thread::yield();
    { std::lock_guard g(irq); r.arm(io); }
    { std::lock_guard g(irq); r.stop(io); }
    { std::lock_guard g(irq); CHECK(!c.line()); c.powered = false; c.accesses = 0; }
    { std::lock_guard g(irq); r.arm(io); CHECK(c.accesses == 0); }
  }
  stop.store(true, std::memory_order_release);
  handler.join();
  std::lock_guard g(irq);
  CHECK(late + c.unpowered == 0 && !r.open);
}

static void dues()
{
  const uint64_t none[] = {0, 0};
  CHECK(sleepUntilDue(1000, 500, 501, none, 2) == 1000);
  const uint64_t some[] = {0, 900, 700, 5000};
  CHECK(sleepUntilDue(1000, 500, 501, some, 4) == 199);
  CHECK(sleepUntilDue(2, 500, 501, some, 4) == 2);
  CHECK(sleepUntilDue(1000, 700, 701, some, 4) == 199);      // the turn has seen this one
  CHECK(sleepUntilDue(1000, 699, 703, some, 4) == 0);        // came due during the turn: nobody has looked at it
  CHECK(sleepUntilDue(1000, 6000, 6000, some, 4) == 1000);   // all behind
}

int main()
{
  receiver();
  sleep();
  ladder();
  idleMinute();
  powerLoss();
  dues();
  std::printf("irq_sleep_host: %s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
