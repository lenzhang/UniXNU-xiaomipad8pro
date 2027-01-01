// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the Bluetooth worker's idle back-off against the driver's own link trackers (HciH4.h's H4AudioStats and
// StockH4.h's LE links, which PianoBluetooth::linksLive() reads): an idle worker climbs the ladder (1 -> 2 -> 4 -> 8 -> 10 ms); a BR/EDR
// ACL link, a synchronous (SCO/eSCO, the A2DP/HFP carriers' companion) link and an LE link (HID over GATT) each keep it at 1 ms for
// as long as they exist; the disconnection lets it climb again after a quiet period; a controller reset forgets the links; the
// switch is read at every turn (0 puts the fixed 1 ms back at once); a command from above (kick) cuts a long interval to 1 ms.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../include poll_backoff_bt_host.cpp -o /tmp/poll_backoff_bt_host && /tmp/poll_backoff_bt_host
#include "StockH4.h"
#include "BtIdleWait.h"
#include "PianoPollBackoff.h"
#include <cstdio>
#include <vector>

using namespace pianobt;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {
// The worker as run() builds it: the same hold expression as PianoBluetooth::linksLive().
struct Worker {
  H4AudioStats audio;
  StockH4 le;
  PianoPollBackoff poll;
  uint32_t max = 10;
  uint64_t now = 100000;
  Worker() { poll.init(1); }
  bool linksLive() const { return audio.bredrLinks() || audio.syncLinks() || le.leLinks(); }
  uint32_t turn(bool work = false)
  {
    const uint32_t ms = poll.step(max, work, linksLive(), now);
    now += ms;
    return ms;
  }
  uint32_t idle(unsigned n)
  {
    uint32_t ms = 0;
    for (unsigned i = 0; i < n; ++i) ms = turn();
    return ms;
  }
  // controller events (packet without the H4 indicator: code, length, parameters)
  void event(const std::vector<uint8_t> &ev)
  {
    audio.onController(kH4Event, ev.data(), ev.size());
    std::vector<uint8_t> h4 = {kH4Event};
    h4.insert(h4.end(), ev.begin(), ev.end());
    CHECK(le.receive(h4.data(), h4.size(), [](const uint8_t *, size_t n) { return n; }) == h4.size());
  }
  static std::vector<uint8_t> aclConnected(uint16_t h)
  {
    std::vector<uint8_t> e = {0x03, 11, 0, uint8_t(h), uint8_t(h >> 8), 1, 2, 3, 4, 5, 6, 0x01, 0};
    return e;
  }
  static std::vector<uint8_t> syncConnected(uint16_t h)
  {
    std::vector<uint8_t> e = {0x2c, 17, 0, uint8_t(h), uint8_t(h >> 8), 1, 2, 3, 4, 5, 6, 0x02, 6, 2, 60, 0, 60, 0, 0x03};
    return e;
  }
  static std::vector<uint8_t> leConnected(uint16_t h)
  {
    std::vector<uint8_t> e = {0x3e, 19, 0x01, 0, uint8_t(h), uint8_t(h >> 8), 1};
    e.resize(21, 0);
    return e;
  }
  static std::vector<uint8_t> disconnected(uint16_t h) { return {0x05, 4, 0, uint8_t(h), uint8_t(h >> 8), 0x13}; }
};

void idleLadder()
{
  Worker w;
  CHECK(!w.linksLive());
  CHECK(w.idle(49) == 1);
  CHECK(w.idle(1) == 2);
  CHECK(w.idle(50) == 4);
  CHECK(w.idle(50) == 8);
  CHECK(w.idle(50) == 10);
  CHECK(w.idle(1000) == 10);
  CHECK(w.poll.backoffs == 4);
}

void linkKeepsItFast(const char *what, const std::vector<uint8_t> &up, const std::vector<uint8_t> &down)
{
  Worker w;
  w.idle(250);
  CHECK(w.poll.cur == 10);
  w.event(up);
  CHECK(w.linksLive());
  CHECK(w.turn() == 1);   // the very next turn is fast again, with no packet found
  CHECK(w.poll.resets == 1);
  // as long as the link exists no quiet period backs it off, however long and however empty
  bool fast = true;
  for (unsigned i = 0; i < 20000; ++i) fast = fast && w.turn() == 1;
  CHECK(fast);
  CHECK(w.poll.backoffs == 4);   // no new transition up since the idle climb
  // the link goes: the quiet count starts from zero
  w.event(down);
  CHECK(!w.linksLive());
  CHECK(w.idle(49) == 1);
  CHECK(w.idle(1) == 2);
  if (failures) std::printf("(%s)\n", what);
}

void severalLinks()
{
  Worker w;
  w.event(Worker::aclConnected(0x10));
  w.event(Worker::syncConnected(0x10));   // a call or an A2DP-companion link on the same handle
  w.event(Worker::leConnected(0x21));
  CHECK(w.audio.bredrLinks() == 1 && w.audio.syncLinks() == 1 && w.le.leLinks() == 1);
  w.event(Worker::disconnected(0x10));    // frees the ACL and the synchronous one on that handle
  CHECK(w.linksLive());                   // the LE link is still there
  CHECK(w.idle(10000) == 1);
  w.event(Worker::disconnected(0x21));
  CHECK(!w.linksLive());
  CHECK(w.idle(50) == 2);
}

void resetForgetsLinks()
{
  Worker w;
  w.event(Worker::leConnected(0x21));
  CHECK(w.linksLive());
  // HCI Reset complete: both trackers forget their links on this event
  std::vector<uint8_t> resetDone = {0x0e, 4, 1, 0x03, 0x0c, 0};
  w.event(resetDone);
  CHECK(!w.linksLive());
}

void workAndKick()
{
  Worker w;
  w.idle(250);
  CHECK(w.poll.cur == 10);
  // bytes on the wire (a packet found by the poll): fast at once
  CHECK(w.turn(true) == 1);
  CHECK(w.poll.cur == 1 && w.poll.resets == 1);
  // a write from above (transportWake): the sleep is skipped and the next turn is fast
  w.idle(250);
  CHECK(w.poll.cur == 10);
  w.poll.kick();
  CHECK(w.poll.kickedSince());
  CHECK(w.turn() == 1);
}

void sysctlMidRun()
{
  Worker w;
  w.idle(250);
  CHECK(w.poll.cur == 10);
  w.max = 0;                  // machdep.piano_bt_poll_backoff=0: today's fixed 1 ms, at once
  CHECK(w.turn() == 1);
  CHECK(w.idle(1000) == 1);
  w.max = 5;                  // on again, lower
  CHECK(w.idle(500) == 5);
  w.max = 10;
  CHECK(w.idle(100) == 10);
}

// The counters of the last packets are published once, at most five seconds later; after that the wait has no time limit.
void countersOnce()
{
  CHECK(idleStatsMs(false, 1000000, 6000000) == 0 && idleStatsMs(false, 9000000, 6000000) == 0);
  CHECK(idleStatsMs(true, 1000000, 6000000) == 5000 && idleStatsMs(true, 5999999, 6000000) == 1);
  CHECK(idleStatsMs(true, 6000000, 6000000) == 1);
}

// Advertising instances that take turns and the coexistence word limit the wait; they no longer keep the worker on its poll.
void idleLooks()
{
  CHECK(idleLimitMs(0, false, false) == 0 && idleLimitMs(4000, false, false) == 4000);
  CHECK(idleLimitMs(0, true, false) == 50 && idleLimitMs(4000, true, true) == 50 && idleLimitMs(1, true, true) == 1);
  CHECK(idleLimitMs(0, false, true) == 500 && idleLimitMs(4000, false, true) == 500 && idleLimitMs(20, false, true) == 20);
}

// The worker's own rule (run()): a link that carried something in the last 500 ms is polled every ms; a quiet one waits for the UART's
// interrupt, if that has shown that it comes, with a look every 50 ms.
void quietLink()
{
  CHECK(!linkBusy(false, 1000, 1000) && linkBusy(true, 1000, 1000) && linkBusy(true, 1499, 1000) && !linkBusy(true, 1500, 1000));
  CHECK(idleLimitMs(0, false, false, true) == 50 && idleLimitMs(4000, false, true, true) == 50 && idleLimitMs(1, false, false, true) == 1);
  for (const auto &up : {Worker::aclConnected(0x32), Worker::syncConnected(0x32), Worker::leConnected(0x32)}) {
    Worker w;
    w.event(up);
    uint64_t moved = w.now;
    unsigned turns = 0, waits = 0;
    const uint64_t from = w.now;
    const auto second = [&](bool proved, auto carries) {
      turns = waits = 0;
      for (const uint64_t end = w.now + 1000; w.now < end; ++turns) {
        const bool work = carries(w.now - from);
        if (work) moved = w.now;
        const IdleWait idle = idleWait(true, work || linkBusy(w.linksLive(), w.now, moved), true, true, proved);
        const uint32_t ms = w.poll.step(w.max, work, w.linksLive(), w.now);
        waits += idle == IdleWait::uart;
        w.now += idle == IdleWait::uart ? idleLimitMs(0, false, false, w.linksLive()) : ms;
      }
    };
    second(true, [](uint64_t at) { return at % 20 < 1; });    // a stream: a packet every 20 ms
    CHECK(turns == 1000 && !waits);
    second(true, [](uint64_t) { return false; });             // its last packet, then nothing: polled for half a second
    CHECK(waits >= 10 && waits <= 11 && turns < 500);
    second(true, [](uint64_t) { return false; });
    CHECK(turns == 20 && waits == 20);
    second(false, [](uint64_t) { return false; });            // no interrupt has come yet in this power cycle: as before
    CHECK(turns == 1000 && !waits);
  }
}

void idleWake()
{
  Worker w;
  CHECK(idleWait(false, false, true, true, true) == IdleWait::poll);
  CHECK(idleWait(true, false, false, false, false) == IdleWait::host);
  CHECK(idleWait(true, true, false, false, false) == IdleWait::host);
  CHECK(idleWait(true, false, true, false, false) == IdleWait::poll);
  CHECK(idleWait(true, false, true, true, false) == IdleWait::probe);
  CHECK(kRxWakeProbeMs == 50);
  CHECK(idleWait(true, false, true, true, true) == IdleWait::uart);
  // A host write makes the turn busy. A UART wake can bring a link, which
  // keeps the next turn fast even if it found no more bytes.
  w.poll.kick();
  CHECK(w.poll.kickedSince());
  CHECK(idleWait(true, true, true, true, true) == IdleWait::poll);
  CHECK(w.turn(true) == 1);
  const std::vector<uint8_t> links[] = {Worker::aclConnected(0x32), Worker::syncConnected(0x32), Worker::leConnected(0x32)};
  for (const auto &up : links) {
    w.event(up);
    CHECK(idleWait(true, w.linksLive(), true, true, true) == IdleWait::poll);
    CHECK(w.turn() == 1);
    w.event(Worker::disconnected(0x32));
    CHECK(idleWait(true, w.linksLive(), true, true, true) == IdleWait::uart);
  }
}
}  // namespace

int main()
{
  idleLadder();
  idleLooks();
  quietLink();
  linkKeepsItFast("br/edr acl", Worker::aclConnected(0x10), Worker::disconnected(0x10));
  linkKeepsItFast("sync", Worker::syncConnected(0x11), Worker::disconnected(0x11));
  linkKeepsItFast("le", Worker::leConnected(0x22), Worker::disconnected(0x22));
  severalLinks();
  resetForgetsLinks();
  workAndKick();
  sysctlMidRun();
  countersOnce();
  idleWake();
  if (failures) {
    std::printf("poll_backoff_bt_host: %d failure(s)\n", failures);
    return 1;
  }
  std::puts("poll_backoff_bt_host: all passed");
  return 0;
}
