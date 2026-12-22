// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of reserved classq pulls against WifiNet.h's real packet queue.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. tx_pull_host.cpp -o /tmp/tx_pull_host && /tmp/tx_pull_host
#include "WifiNet.h"
#include "WifiTxPull.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// kIOReturnNoResources, the IOKit value outputStart answers when the ring has no room (the model's host test needs no IOKit).
constexpr uint32_t kIOReturnNoResources = 0xe00002c2u;
constexpr uint32_t kIOReturnSuccess = 0;

// The family's classq and the driver's outputStart, at the model's granularity: a frame is its length, dequeueOutputPackets
// hands a batch at a time, and sendOutput sends against the real ring.
static void pop(NetQueue &queue, bool sent)
{
  CHECK(netQueueTake(queue).packet);
  netQueueAccount(queue, sent);
}

struct FakeFamily {
  TxPullModel &pull;
  NetQueue &ring;
  std::deque<uint32_t> classq;   // frame lengths waiting for the pull
  uint64_t signals = 0;          // the driver's signalOutputThread calls
  uint64_t dropped = 0;          // frames the ring refused (ENOBUFS)
  uint64_t nextTicket = 0;
  uint32_t largestBatch = 0;
  bool injectEapol = false;

  // sendOutput: 0 the ring took it, ENOBUFS full ring, ENETDOWN no link, EMSGSIZE bad length
  int send(bool linkUp, uint32_t length, uint64_t ticket)
  {
    if (!linkUp) return ENETDOWN;
    if (length < 14 || length > PIANO_WIFI_NET_FRAME_MAX) return EMSGSIZE;
    static uint8_t frame[PIANO_WIFI_NET_FRAME_MAX] = {};
    if (!netQueueConsumeReservation(ring, ticket)) return ENETDOWN;
    const int rc = netQueuePut(ring, frame, length, false) ? 0 : ENOBUFS;
    if (rc) ++dropped;
    return rc;
  }

  // Model the family's packet list using frame lengths, and spend one reserved credit per valid send.
  uint32_t outputStart(bool linkUp)
  {
    ++pull.outputStartCalls;
    bool full = false;
    while (pull.wantFrame(full)) {
      const uint64_t ticket = ++nextTicket;
      const uint32_t count = linkUp ? netQueueReserveBatch(ring, ticket, kTxPullBatch) : 0;
      if (!count) {
        ++pull.fullStops;
        full = true;
        break;
      }
      if (injectEapol) {
        static uint8_t eapol[60] = {};
        CHECK(netQueuePut(ring, eapol, sizeof eapol, true));
        injectEapol = false;
      }
      uint32_t got = 0;
      for (; got < count && !classq.empty(); ++got) {
        const uint32_t length = classq.front();
        classq.pop_front();
        if (send(linkUp, length, ticket) == kTxPullRingFull) full = true;
      }
      pull.dequeued += got;
      if (got > largestBatch) largestBatch = got;
      netQueueRelease(ring, ticket);
      if (full) ++pull.fullStops;
      if (!got) break;
    }
    return full ? kIOReturnNoResources : kIOReturnSuccess;
  }

  // PianoWifi's level8Transmit turn: every pop (sent, or dropped when the station is not ready) frees a
  // slot; one completions callback per turn with pops — the driver signals when the model says so.
  void transmitTurn(bool linkUp, bool txReady)
  {
    for (unsigned budget = 0; budget < kNetTxTurnBudget; ++budget) {
      const NetFrame *f = netQueuePeek(ring);
      if (!f) break;
      (void)linkUp;
      pop(ring, txReady);
    }
    if (pull.completionTurn()) ++signals;
  }
};

static void testFullStop()
{
  TxPullModel pull;
  pull.configured = true;
  static NetQueue ring;
  FakeFamily family{pull, ring, {}, 0};
  const unsigned queued = kNetQueueSlots + 44;
  for (unsigned i = 0; i < queued; ++i) family.classq.push_back(60);
  CHECK(family.outputStart(true) == kIOReturnNoResources);
  // One of the usable slots remains available to the EAPOL producer.
  CHECK(pull.outputStartCalls == 1 && pull.dequeued == kNetQueueSlots - 2 && pull.fullStops == 1);
  CHECK(family.dropped == 0 && netQueueCount(ring) == kNetQueueSlots - 2);
  CHECK(family.classq.size() == queued - (kNetQueueSlots - 2) && pull.signals == 0);
}

static void testSustainedLoad()
{
  // Sustained upload: each transmit turn frees some room and every dequeued frame finds a slot.
  TxPullModel pull;
  pull.configured = true;
  CHECK(pull.active());
  static NetQueue ring;   // 1024 packet slots (WifiNet.h): static so the model's stack stays small
  FakeFamily family{pull, ring, {}, 0};
  const unsigned total = 4000;
  for (unsigned i = 0; i < total; ++i) family.classq.push_back(60);
  while (family.classq.size() + netQueueCount(ring) > 0) {
    family.outputStart(true);          // drains exactly the room the last turn freed; a full ring stops it (nothing dequeued)
    family.transmitTurn(true, true);   // the firmware's turn: one signalOutputThread
  }
  CHECK(pull.dequeued == total);
  CHECK(ring.sent == total);     // every frame made the ring and every one went out
  CHECK(ring.full == 0);         // not one send was refused: each dequeue had a reservation
  CHECK(family.dropped == 0);
  CHECK(family.signals == pull.signals && pull.signals == pull.turns);
  CHECK(pull.fullStops > 0);     // the pull was stopped by the full ring (never by a lost frame)
}

static void testSignalAndDrain()
{
  TxPullModel pull;
  pull.configured = true;
  CHECK(pull.active());
  static NetQueue ring;   // 1024 packet slots (WifiNet.h): static so the model's stack stays small
  FakeFamily family{pull, ring, {}, 0};
  // A transmit turn frees at most its budget of slots, and never more than the ring holds (the budget is half the queue since
  // 2026-12-12; it was 64 frames).
  const unsigned turnFrees = kNetTxTurnBudget < kNetQueueSlots - 1 ? kNetTxTurnBudget : kNetQueueSlots - 1;
  const unsigned total = kNetQueueSlots + 2 * turnFrees;
  for (unsigned i = 0; i < total; ++i) family.classq.push_back(60);
  CHECK(family.outputStart(true) == kIOReturnNoResources);
  CHECK(pull.fullStops == 1 && family.dropped == 0 && pull.dequeued == kNetQueueSlots - 2);
  // one transmit turn that freed slots: exactly one signalOutputThread, then the pull runs again and stops again
  family.transmitTurn(true, true);
  CHECK(family.signals == 1 && pull.signals == 1 && pull.turns == 1);
  CHECK(family.outputStart(true) == kIOReturnNoResources);
  CHECK(pull.fullStops == 2 && pull.dequeued == kNetQueueSlots - 2 + turnFrees);
  // the whole exchange: a signal per freed turn, each restart drains the room the turn freed, until the classq is empty
  while (!family.classq.empty()) {
    family.transmitTurn(true, true);
    CHECK(family.signals == pull.signals);
    family.outputStart(true);
  }
  CHECK(pull.dequeued == total);
  CHECK(family.signals == pull.signals && pull.signals == pull.turns);
  CHECK(family.dropped == 0);
  // the ring drains the same way (turns only; the classq has nothing left to pull)
  while (netQueueCount(ring)) family.transmitTurn(true, true);
  CHECK(netQueueCount(ring) == 0);
  // the classq is empty and the ring has room: the pull asks, finds nothing, succeeds — nothing dequeued, nothing counted
  const uint64_t stops = pull.fullStops, outs = pull.outputStartCalls, dq = pull.dequeued;
  CHECK(family.outputStart(true) == kIOReturnSuccess);
  CHECK(pull.fullStops == stops && pull.outputStartCalls == outs + 1 && pull.dequeued == dq);
}

static void testReservedRoom()
{
  static uint8_t frame[60] = {};
  static NetQueue ring;   // 1024 packet slots (WifiNet.h): static so the model's stack stays small
  for (unsigned i = 0; i < kNetQueueSlots - 3; ++i) CHECK(netQueuePut(ring, frame, sizeof frame, false));
  CHECK(netQueueRoom(ring) == 2);
  CHECK(netQueueReserve(ring, 1));
  CHECK(!netQueueReserve(ring, 2));
  CHECK(netQueuePut(ring, frame, sizeof frame, true));   // EAPOL claims the unreserved slot during dequeue
  CHECK(netQueueRoom(ring) == 0 && !netQueuePut(ring, frame, sizeof frame, true));
  CHECK(netQueueRelease(ring, 1) && netQueuePut(ring, frame, sizeof frame, false));
  CHECK(netQueueCount(ring) == kNetQueueSlots - 1 && !netQueueReserve(ring, 3));
  pop(ring, true);
  CHECK(!netQueueReserve(ring, 4) && netQueueRoom(ring) == 1);   // the final slot remains open for 802.1X
  pop(ring, true);
  CHECK(netQueueReserve(ring, 4));
  CHECK(netQueueRelease(ring, 4) && netQueueRoom(ring) == 2);   // empty or invalid dequeue gives its slot back

  CHECK(netQueueReserve(ring, 5));
  netQueueClear(ring, [](void *) {});   // link loss invalidates a dequeue in flight
  CHECK(netQueueRoom(ring) == kNetQueueSlots - 1);
  CHECK(netQueueReserve(ring, 6));
  CHECK(!netQueueRelease(ring, 5));   // stale output cannot send over a rejoin or cancel its credit
  CHECK(netQueueRoom(ring) == kNetQueueSlots - 2 && netQueueRelease(ring, 6));
}

static void testBatchDequeue()
{
  TxPullModel pull;
  pull.configured = true;
  static NetQueue ring;   // 1024 packet slots (WifiNet.h): static so the model's stack stays small
  FakeFamily family{pull, ring, {}, 0};
  CHECK(kTxPullBatch == 64 && kNetTxTurnBudget == 512 && kNetQueueSlots == 1024);
  const uint32_t fill = kNetQueueSlots - 1 - kTxPullBatch - 1;
  static uint8_t frame[60] = {};
  for (uint32_t i = 0; i < fill; ++i) CHECK(netQueuePut(ring, frame, sizeof frame, false));
  for (uint32_t i = 0; i < 70; ++i) family.classq.push_back(14 + i);
  family.injectEapol = true;
  CHECK(family.outputStart(true) == kIOReturnNoResources);
  CHECK(family.largestBatch == kTxPullBatch && pull.dequeued == kTxPullBatch &&
        family.classq.size() == 70 - kTxPullBatch);
  CHECK(netQueueRoom(ring) == 0 && ring.reserved == 0 && family.dropped == 0);
  for (uint32_t i = 0; i < fill; ++i) pop(ring, true);
  CHECK(netQueuePeek(ring)->eapol);
  pop(ring, true);
  for (uint32_t i = 0; i < kTxPullBatch; ++i) {
    CHECK(netQueuePeek(ring)->length == 14 + i);
    pop(ring, true);
  }
  family.classq.push_back(13);  // malformed packet leaves one unused credit in a short pull
  CHECK(family.outputStart(true) == kIOReturnSuccess);
  CHECK(family.classq.empty() && netQueueCount(ring) == 70 - kTxPullBatch && ring.reserved == 0 && ring.reservation == 0);
  for (uint32_t i = kTxPullBatch; i < 70; ++i) {
    CHECK(netQueuePeek(ring)->length == 14 + i);
    pop(ring, true);
  }
  CHECK(!netQueueCount(ring) && netQueueRoom(ring) == kNetQueueSlots - 1 && pull.dequeued == 71);
  CHECK(pull.fullStops == 1 && family.dropped == 0);

  CHECK(netQueueReserveBatch(ring, 100, kTxPullBatch) == kTxPullBatch && netQueueConsumeReservation(ring, 100));
  CHECK(ring.reserved == kTxPullBatch - 1);
  netQueueClear(ring, [](void *) {});  // a link change invalidates every unused credit
  CHECK(netQueueReserveBatch(ring, 101, kTxPullBatch) == kTxPullBatch);
  CHECK(!netQueueConsumeReservation(ring, 100) && !netQueueRelease(ring, 100));
  CHECK(ring.reserved == kTxPullBatch && netQueueRelease(ring, 101) && netQueueRoom(ring) == kNetQueueSlots - 1);
}

static void testNonFullRefusalsKeepPulling()
{
  TxPullModel pull;
  pull.configured = true;
  static NetQueue ring;   // 1024 packet slots (WifiNet.h): static so the model's stack stays small
  FakeFamily family{pull, ring, {}, 0};
  // the link is down: reservation returns 0 and the pull stops before a dequeue — the classq keeps all three frames
  family.classq.push_back(13);   // EMSGSIZE (too short) once the link is up
  family.classq.push_back(60);
  family.classq.push_back(60);
  CHECK(family.outputStart(false) == kIOReturnNoResources);
  CHECK(pull.dequeued == 0 && pull.fullStops == 1 && family.dropped == 0);
  CHECK(family.classq.size() == 3 && netQueueCount(ring) == 0);
  // the link's up (netLink signaled the restart): the pull runs; a bad length drops its frame without stopping the pull, and the ring never refuses one
  CHECK(family.outputStart(true) == kIOReturnSuccess);
  CHECK(pull.dequeued == 3);
  CHECK(pull.fullStops == 1);
  CHECK(family.dropped == 0 && netQueueCount(ring) == 2);
}

static void testNotConfigured()
{
  TxPullModel pull;
  // The family never configured this interface for output pull.
  CHECK(!pull.active());
  static NetQueue ring;   // 1024 packet slots (WifiNet.h): static so the model's stack stays small
  FakeFamily family{pull, ring, {}, 0};
  for (unsigned i = 0; i < 8; ++i) family.classq.push_back(60);
  CHECK(family.outputStart(true) == kIOReturnSuccess && pull.dequeued == 0);
  ring.slot[ring.tail].length = 60;
  ring.tail = (ring.tail + 1) % kNetQueueSlots;
  CHECK(!pull.completionTurn() && family.signals == 0 && pull.turns == 1);
}

static void testTurnBudget()
{
  // One transmit turn sends kNetTxTurnBudget frames (WifiNet.h): half the queue since 2026-12-12, so a full queue is two turns
  // of the ladder's thread. At the 64 frames of before it took four turns — four of the ladder's control passes, about 1.2 ms
  // each — for the same frames, which held the host's transmit at 79 MB/s on HE160. Each turn is still one signal, never one a
  // frame.
  CHECK(kNetTxTurnBudget == 512 && kNetQueueSlots == 1024 && kNetTxTurnBudget < kNetQueueSlots - 1);
  TxPullModel pull;
  pull.configured = true;
  static NetQueue ring;   // 1024 packet slots (WifiNet.h): static so the model's stack stays small
  FakeFamily family{pull, ring, {}, 0};
  static uint8_t frame[60] = {};
  for (unsigned i = 0; i < kNetQueueSlots - 1; ++i) CHECK(netQueuePut(ring, frame, sizeof frame, false));
  family.transmitTurn(true, true);
  CHECK(netQueueCount(ring) == kNetQueueSlots - 1 - kNetTxTurnBudget && ring.sent == kNetTxTurnBudget &&
        ring.dropped == 0 && family.signals == 1);
  family.transmitTurn(true, true);
  CHECK(netQueueCount(ring) == 0 && ring.sent == kNetQueueSlots - 1 && family.signals == 2);
  for (unsigned i = 0; i < 100; ++i) CHECK(netQueuePut(ring, frame, sizeof frame, false));   // under the budget: ends with the queue
  family.transmitTurn(true, true);
  CHECK(netQueueCount(ring) == 0 && ring.sent == kNetQueueSlots - 1 + 100 && family.signals == 3);
  // frames the station cannot send yet are dropped by the turn and free their slots the same way
  for (unsigned i = 0; i < 5; ++i) CHECK(netQueuePut(ring, frame, sizeof frame, false));
  family.transmitTurn(true, false);
  CHECK(netQueueCount(ring) == 0 && ring.sent == kNetQueueSlots - 1 + 100 && ring.dropped == 5 && family.signals == 4);
}

static void testFormat()
{
  TxPullModel pull;
  pull.configured = true;
  ++pull.outputStartCalls;
  pull.dequeued = 128;
  pull.fullStops = 1;
  pull.signals = 3;
  pull.turns = 12;
  char line[192];
  size_t n = pull.format(line, sizeof line);
  CHECK(n == strlen(line));
  CHECK(strstr(line, "PianoWifiTxPullV1 mode=1 pull=1") == line);
  CHECK(strstr(line, "outstart=1 dequeued=128 fullstops=1 signals=3 turns=12"));
  CHECK(!strchr(line, ':'));
  pull.configured = false;
  n = pull.format(line, sizeof line);
  CHECK(strstr(line, "PianoWifiTxPullV1 mode=1 pull=0") == line);
  // a short buffer: truncated, NUL-terminated, never past capacity
  char small[24];
  memset(small, 'x', sizeof small);
  n = pull.format(small, sizeof small);
  CHECK(n == sizeof small - 1 && small[sizeof small - 1] == 0 && strncmp(small, "PianoWifiTxPullV1 mode=", 23) == 0);
  char one[1] = {'x'};
  CHECK(pull.format(one, 1) == 0 && one[0] == 0);
  CHECK(pull.format(nullptr, 0) == 0);
}

int main()
{
  testFullStop();
  testSustainedLoad();
  testSignalAndDrain();
  testReservedRoom();
  testBatchDequeue();
  testNonFullRefusalsKeepPulling();
  testNotConfigured();
  testTurnBudget();
  testFormat();
  if (failures) {
    std::printf("tx_pull_host: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("tx_pull_host: all checks passed\n");
  return 0;
}
