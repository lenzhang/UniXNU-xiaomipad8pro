// SPDX-License-Identifier: GPL-2.0-or-later
// The CSID's interrupt handler (CameraIrq.h) alone: the three lines' facts, the order of its accesses (camss-csid-980.c csid_isr),
// what it queues and when it wakes, a full ring, and its race with a teardown on two threads. The streams on it: camera_host.cpp
// (testIrq...).
#include <atomic>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include "CameraIrq.h"

using namespace pianocamera;

static int failures;
#define CHECK(x) \
  do { \
    if (!(x)) { \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
      ++failures; \
    } \
  } while (0)

// A block's registers: the CLEAR words are staged and applied by IRQ_CMD.
struct Csid {
  const CsidIrqRegs &q;
  std::map<uint32_t, uint32_t> r;
  std::vector<std::string> log;
  uint32_t rd(uint32_t off)
  {
    log.push_back("r" + std::to_string(off));
    return r[off];
  }
  void wr(uint32_t off, uint32_t v)
  {
    log.push_back("w" + std::to_string(off));
    r[off] = v;
    if (off != kCsidIrqCmd) return;
    CHECK(v == 1);
    r[q.topStatus] &= ~r[q.topClear];
    r[q.bufStatus] &= ~r[q.bufClear];
    r[q.pathStatus] &= ~r[q.pathClear];
  }
  bool fire(CsidIrq &irq, uint64_t ticks, uint32_t top, uint32_t buf, uint32_t path)
  {
    r[q.topStatus] |= top;
    r[q.bufStatus] |= buf;
    r[q.pathStatus] |= path;
    return irq.handle(q, ticks, [this](uint32_t off) { return rd(off); }, [this](uint32_t off, uint32_t v) { wr(off, v); });
  }
};

static void testFacts()
{
  // sm8750.dtsi and our boot DTB: SPI 601, 603, 605 (rising edge); camss-csid-980.c's offsets, full and lite.
  const struct {
    uint32_t intid;
    uint64_t pa;
    uint32_t top, buf, path, topDone, done;
  } want[3] = {{633, 0x0ad27000, 0x84, 0xa4, 0xd4, 1u << 3, 1u << 3},
               {635, 0x0ad2a000, 0x84, 0xa4, 0xd4, 1u << 3, 1u << 3},
               {637, 0x0ad6d000, 0x7c, 0x8c, 0xec, 1u << 13, 1u << 1}};
  for (unsigned i = 0; i < kCsidIrqCount; ++i) {
    const CsidIrqRegs &q = kCsidIrqs[i];
    CHECK(q.intid == want[i].intid && q.pa == want[i].pa && q.sofIrq == (i != kCsidIrqLite));
    CHECK(q.topStatus == want[i].top && q.topMask == want[i].top + 4 && q.topClear == want[i].top + 8);
    CHECK(q.bufStatus == want[i].buf && q.bufMask == want[i].buf + 4 && q.bufClear == want[i].buf + 8);
    CHECK(q.pathStatus == want[i].path && q.pathClear == want[i].path + 8);
    CHECK(q.rstDone == 1 && q.topBufDone == want[i].topDone && q.bufDone == want[i].done);
    CHECK(!(q.fatal & ~q.errors) && !(q.errors & (q.sof | q.eof | q.rupDone)));
  }
}

static void testHandler()
{
  for (const CsidIrqRegs &q : kCsidIrqs) {
    CsidIrq irq;
    Csid c{q, {}, {}};
    CsidEvent e;
    // Not armed: no register touched, whatever is set.
    CHECK(!c.fire(irq, 1, q.topBufDone, q.bufDone, q.eof) && c.log.empty() && irq.counts().offClock == 1 && !irq.next(e));
    irq.arm(q);
    CHECK(irq.armed() && irq.counts().offClock == 0);
    // The reference's order, once each, the command last; the status read is the status cleared.
    CHECK(c.fire(irq, 7, 0, 0, 0));
    const std::vector<std::string> order = {"r" + std::to_string(q.topStatus),  "w" + std::to_string(q.topClear),
                                            "r" + std::to_string(q.bufStatus),  "w" + std::to_string(q.bufClear),
                                            "r" + std::to_string(q.pathStatus), "w" + std::to_string(q.pathClear),
                                            "w" + std::to_string(kCsidIrqCmd)};
    CHECK(c.log == order && !c.r[q.topStatus] && !c.r[q.bufStatus] && !c.r[q.pathStatus]);
    CHECK(irq.next(e) && e.ticks == 7 && e.top == q.topBufDone && e.buf == q.bufDone && e.path == q.eof && !irq.next(e));
    // The reset's completion wakes; no status set is counted and neither queued nor a wake-up.
    CHECK(c.fire(irq, 8, q.rstDone, 0, 0) && irq.next(e) && e.top == q.rstDone && !e.buf);
    CHECK(!c.fire(irq, 9, 0, 0, 0) && !irq.next(e) && irq.counts().empty == 1);
    // A frame of the full CSID: its start queued with its own time but no wake-up, what comes between carried to the frame's end.
    // The lite's path bits all travel with the frame's end.
    const uint32_t error = q.errors & (0u - q.errors);
    CHECK(!c.fire(irq, 10, 0, 0, q.sof));
    CHECK(irq.next(e) == q.sofIrq);
    if (q.sofIrq) CHECK(e.ticks == 10 && e.path == q.sof && !e.buf);
    CHECK(!c.fire(irq, 11, 0, 0, q.rupDone) && !c.fire(irq, 12, 0, 0, error) && !c.fire(irq, 13, 0, 0, q.eof) && !irq.next(e));
    CHECK(c.fire(irq, 14, q.topBufDone, q.bufDone, 0) && irq.next(e) && e.ticks == 14 && e.buf == q.bufDone);
    CHECK(e.path == (q.rupDone | error | q.eof | (q.sofIrq ? 0 : q.sof)));
    CHECK(c.fire(irq, 15, q.topBufDone, q.bufDone, 0) && irq.next(e) && !e.path);   // carried once
    CHECK(irq.counts().done == 3 && irq.counts().interrupts == 8 && irq.counts().dropped == 0);
    // Another line's interrupt while this one is armed: that block is not ours to touch.
    const CsidIrqRegs &other = &q == &kCsidIrqs[0] ? kCsidIrqs[1] : kCsidIrqs[0];
    Csid o{other, {}, {}};
    CHECK(!o.fire(irq, 16, other.topBufDone, other.bufDone, 0) && o.log.empty() && irq.counts().offClock == 1);
    // A full ring keeps the oldest events and counts the rest; every status is still cleared.
    for (unsigned i = 0; i < CsidIrq::kRing + 5; ++i) CHECK(c.fire(irq, 100 + i, q.topBufDone, q.bufDone, 0));
    CHECK(irq.counts().dropped == 5 && !c.r[q.bufStatus]);
    for (unsigned i = 0; i < CsidIrq::kRing; ++i) CHECK(irq.next(e) && e.ticks == 100 + i);
    CHECK(!irq.next(e));
    CHECK(c.fire(irq, 200, q.topBufDone, q.bufDone, 0) && irq.next(e) && e.ticks == 200);
    irq.disarm([] {});
    c.log.clear();
    CHECK(!c.fire(irq, 201, q.topBufDone, q.bufDone, 0) && c.log.empty() && !irq.armed());
    irq.arm(q);   // a new stream starts empty
    CHECK(!irq.next(e) && irq.counts().interrupts == 0 && irq.counts().offClock == 0);
  }
}

// The handler on one thread as fast as it goes, the owner arming and tearing down on another: after disarm() returns the block's
// clocks go off, and no access may come after that.
static void testTeardownRace()
{
  CsidIrq irq;
  std::atomic<bool> clocked{false}, stop{false};
  std::atomic<unsigned> offClock{0}, handled{0};
  const CsidIrqRegs &q = kCsidIrqs[0];
  std::thread cpu([&] {
    const auto access = [&] {
      if (!clocked.load()) ++offClock;
    };
    while (!stop.load())
      if (irq.handle(q, 1, [&](uint32_t) { access(); return 1u << 3; }, [&](uint32_t, uint32_t) { access(); })) ++handled;
  });
  uint64_t events = 0;
  unsigned cycles = 0;
  for (; cycles < 20000; ++cycles) {
    clocked = true;
    irq.arm(q);
    CsidEvent e;
    const bool wait = cycles % 50 == 49;   // most teardowns come at once, some after an event
    while (wait && !irq.next(e)) std::this_thread::yield();
    if (wait) {
      CHECK(e.buf == 1u << 3);
      ++events;
    }
    irq.disarm([] { std::this_thread::yield(); });
    clocked = false;
  }
  stop = true;
  cpu.join();
  CHECK(offClock == 0 && events == 400 && handled >= events);
  std::printf("camera_irq_host: %u teardowns against a running handler: %u interrupts handled, %llu events taken, %u accesses off clock\n",
              cycles, handled.load(), (unsigned long long)events, offClock.load());
}

int main()
{
  testFacts();
  testHandler();
  testTeardownRace();
  std::printf(failures ? "camera_irq_host: %d check(s) FAILED\n" : "camera_irq_host: all checks passed\n", failures);
  return failures ? 1 : 0;
}
