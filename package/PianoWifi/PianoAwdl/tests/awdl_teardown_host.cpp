// SPDX-License-Identifier: BSD-2-Clause-Patent
// AWDL goes down while frames are on their way (W-579): PianoAwdlQueues.cpp and the received Action frames' ring as they are,
// against a model of the two Apple families. Every order of a frame, a packet, a pass of the work loop and the steps of the
// teardown has to end without a use of a packet that has no buffer and with each packet given back once.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Ihostkit -I.. awdl_teardown_host.cpp -o /tmp/awdl_teardown_host && /tmp/awdl_teardown_host
//
// The model's rules are read from macOS 27.3.1 (26C91), IOSkywalkFamily and IO80211Family:
//   - allocatePacket() gives a packet without a buffer, prepareWithQueue() attaches it, the end of the packet detaches it;
//     getDataVirtualAddress() reads the buffer without asking whether there is one;
//   - a completion queue takes packets only while it is enabled and its interface holds it, and else returns an error;
//   - actionFrameInput() keeps a frame while AWDL is on and its queue has room, and hands every other one to sendToBpfTap(),
//     which copies it into the packet allocBpfResources() took from getTxPacketPool(), or returns if there is none.
#include <algorithm>
#include <memory>
#include <stdio.h>

#include "../PianoAwdlQueues.cpp"
#include "../PianoAwdlState.h"

#define CHECK(c)                                              \
  do {                                                        \
    if (!(c)) {                                               \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
      exit(1);                                                \
    }                                                         \
  } while (0)

static int gPanics;   // uses of a packet without a buffer

class IOSkywalkPacket : public OSObject {
public:
  bool live = false, buffer = false;
  uint16_t offset = 0;
  uint32_t length = 0;
  uint8_t bytes[2048] = {};
};
class IOSkywalkPacketBufferPool : public OSObject {
public:
  std::vector<std::unique_ptr<IOSkywalkPacket>> packets;
  int out = 0;
};

namespace {

class HostQueue : public IOEventSource {
public:
  IOSkywalkPacketBufferPool *pool = nullptr;
  uint32_t depth = 0;
  bool held = true;   // by the interface: from its registration until the family lets its queues go
  SubmitAction submit = nullptr;
  void *context = nullptr;
  uint32_t taken = 0;
  bool takes(uint32_t count) const { return count && count < depth && enabled && held; }
};

IOEventSource *makeQueue(IOSkywalkPacketBufferPool *pool, uint32_t depth, SubmitAction submit, void *context)
{
  auto *q = new HostQueue;
  q->pool = pool;
  q->depth = depth;
  q->submit = submit;
  q->context = context;
  q->enabled = false;
  return q;
}

// The symbols PianoAwdlQueues.cpp imports from IOSkywalkFamily.
extern "C" IOSkywalkPacketBufferPool *skywalkMakePool(const char *, OSObject *, uint32_t, const PoolOptions *)
{ return new IOSkywalkPacketBufferPool; }
extern "C" IOEventSource *skywalkMakeTxSubmit(IOSkywalkPacketBufferPool *p, uint32_t n, uint32_t, OSObject *, SubmitAction a, void *c, uint32_t)
{ return makeQueue(p, n, a, c); }
extern "C" IOEventSource *skywalkMakeTxComplete(IOSkywalkPacketBufferPool *p, uint32_t n, uint32_t, OSObject *, TxCompletionAction, void *, uint32_t)
{ return makeQueue(p, n, nullptr, nullptr); }
extern "C" IOEventSource *skywalkMakeRxSubmit(IOSkywalkPacketBufferPool *p, uint32_t n, uint32_t, uint32_t, OSObject *, SupplyAction, void *, uint32_t)
{ return makeQueue(p, n, nullptr, nullptr); }
extern "C" IOEventSource *skywalkMakeRxComplete(IOSkywalkPacketBufferPool *p, uint32_t n, uint32_t, OSObject *, RxCompletionAction, void *, uint32_t)
{ return makeQueue(p, n, nullptr, nullptr); }
extern "C" IOReturn skywalkAllocPacket(IOSkywalkPacketBufferPool *p, uint32_t, IOSkywalkPacket **out, uint32_t)
{
  auto it = std::find_if(p->packets.begin(), p->packets.end(), [](const auto &k) { return !k->live; });
  if (it == p->packets.end()) it = p->packets.insert(it, std::make_unique<IOSkywalkPacket>());
  (*it)->live = true;
  ++p->out;
  *out = it->get();
  return kIOReturnSuccess;
}
extern "C" void skywalkFreePacket(IOSkywalkPacketBufferPool *p, IOSkywalkPacket *k)
{
  CHECK(k->live);   // given back twice
  k->live = k->buffer = false;
  --p->out;
}
extern "C" IOReturn skywalkPreparePacket(IOSkywalkPacket *k, IOEventSource *q, uint32_t, uint32_t)
{
  CHECK(k->live && q);
  k->buffer = true;
  return kIOReturnSuccess;
}
extern "C" IOReturn skywalkCompletePacket(IOSkywalkPacket *k, IOEventSource *, uint32_t, uint32_t)
{
  CHECK(k->live);
  return kIOReturnSuccess;
}
extern "C" IOReturn skywalkSetPacketOffsetAndLength(IOSkywalkPacket *k, uint16_t offset, uint32_t length)
{
  if (!k->buffer) return kIOReturnBadArgument;
  k->offset = offset;
  k->length = length;
  return kIOReturnSuccess;
}
extern "C" IOReturn skywalkSetPacketLength(IOSkywalkPacket *k, uint32_t length) { return skywalkSetPacketOffsetAndLength(k, k->offset, length); }
extern "C" IOReturn skywalkSetHeadroom(IOSkywalkPacket *, uint8_t) { return kIOReturnSuccess; }
extern "C" IOReturn skywalkSetLinkHeaderLength(IOSkywalkPacket *, uint8_t) { return kIOReturnSuccess; }
extern "C" uint32_t skywalkPacketBuffers(const IOSkywalkPacket *k) { return k->buffer ? 1u : 0u; }
extern "C" uint32_t skywalkPacketLength(const IOSkywalkPacket *k) { return k->length; }
extern "C" uint16_t skywalkPacketOffset(const IOSkywalkPacket *k) { return k->offset; }
extern "C" uint64_t skywalkPacketAddress(const IOSkywalkPacket *k)
{
  if (!k->buffer) {
    ++gPanics;
    return 0u;
  }
  return reinterpret_cast<uint64_t>(k->bytes);
}
IOReturn enqueue(IOEventSource *source, IOSkywalkPacket *const *packets, uint32_t count)
{
  auto *q = static_cast<HostQueue *>(source);
  if (!q->takes(count)) return kIOReturnBadArgument;
  for (uint32_t i = 0; i < count; ++i) skywalkFreePacket(q->pool, packets[i]);
  q->taken += count;
  return kIOReturnSuccess;
}
extern "C" IOReturn skywalkEnqueueTx(IOEventSource *q, IOSkywalkPacket *const *p, uint32_t n, uint32_t) { return enqueue(q, p, n); }
extern "C" IOReturn skywalkEnqueueRx(IOEventSource *q, IOSkywalkPacket *const *p, uint32_t n, uint32_t) { return enqueue(q, p, n); }

// IO80211AWDLPeerManager::actionFrameInput() and IO80211VirtualInterface::sendToBpfTap().
struct Family {
  bool awdlOn = true;
  uint32_t room = 128;
  IOSkywalkPacket *monitorPacket = nullptr;
  uint32_t kept = 0, turnedDown = 0;

  void actionFrameInput()
  {
    if (awdlOn && room) {
      --room;
      ++kept;
      return;
    }
    ++turnedDown;
    if (!monitorPacket) return;
    (void)skywalkSetPacketLength(monitorPacket, 64u);
    (void)skywalkPacketAddress(monitorPacket);
  }
};

struct Rig {
  IOService *owner = new IOService;
  IOWorkLoop *loop = new IOWorkLoop;
  PianoAwdlQueues queues{};
  piano_awdl::State state{};
  std::unique_ptr<piano_awdl::ActionRxRing> ring = std::make_unique<piano_awdl::ActionRxRing>();
  Family family;
  IOSkywalkPacketQueue *q[PianoAwdlQueues::kQueues]{};

  HostQueue *queue(uint32_t i) { return reinterpret_cast<HostQueue *>(q[i]); }
  Rig()
  {
    CHECK(queues.open(owner, loop, [](void *, const uint8_t *, uint32_t) { return 0; }, nullptr) == kIOReturnSuccess);
    queues.registrationQueues(q);
    queues.enableQueues();
    sync(1u);
  }
  ~Rig()
  {
    loop->release();
    owner->release();
  }
  void sync(uint32_t on)
  {
    uint8_t arg[0x0c]{};
    piano_awdl::storeU32(arg, 0x08u, on);
    CHECK(piano_awdl::handleSetSyncEnabled(state, arg));
  }
  void actionFrame()
  {
    uint8_t frame[piano_awdl::kDot11MgmtHdrBytes + 64u]{0xd0u};
    CHECK(ring->push(frame, sizeof frame, 6u, -40, 1u, 1u));
  }
  void dataFrame()
  {
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 1}, payload[40] = {};
    CHECK(queues.enqueueRxParts(mac, mac, 0x86ddu, payload, sizeof payload));
  }
  void send(uint32_t count)
  {
    HostQueue *tx = queue(kTxSubmit);
    if (!tx->enabled || !tx->held) return;
    std::vector<IOSkywalkPacket *> list(count);
    for (auto &k : list) {
      skywalkAllocPacket(tx->pool, 1u, &k, 0u);
      skywalkPreparePacket(k, tx, 0u, 0u);
      skywalkSetPacketOffsetAndLength(k, 0u, 60u);
    }
    CHECK(tx->submit(nullptr, nullptr, list.data(), count, tx->context) == count);
  }
  void pass()
  {
    while (piano_awdl::takeActionRx(state, *ring)) family.actionFrameInput();
    loop->pass();
  }
};

enum Step { kAction, kData, kSend, kPass, kFamilyOff, kSyncOff, kQueuesOff, kSteps };
enum Ending { kDisable, kLetGo, kLetGoThenDisable, kEndings };   // what happens to the queues in the step kQueuesOff

void run(const int (&order)[kSteps], int ending, bool comesBack)
{
  {
    Rig r;
    for (const int step : order) {
      switch (step) {
      case kAction: r.actionFrame(); break;
      case kData: r.dataFrame(); break;
      case kSend: r.send(3u); break;
      case kPass: r.pass(); break;
      case kFamilyOff: r.family.awdlOn = false; break;
      case kSyncOff: {
        r.sync(0u);
        piano_wifi_awdl_config cfg{};
        const uint8_t mac[6] = {2, 0, 0, 0, 0, 1};
        piano_awdl::buildRadioConfig(r.state, mac, true, cfg);
        CHECK(!cfg.enabled);   // the radio stops by the same value as the ring
        break;
      }
      case kQueuesOff:
        if (ending != kDisable) {
          for (uint32_t i = 0; i < PianoAwdlQueues::kQueues; ++i) r.queue(i)->held = false;
        }
        if (ending != kLetGo) r.queues.disableQueues();
        break;
      }
    }
    const uint32_t before = r.family.kept + r.family.turnedDown;
    r.actionFrame();   // one more that was still in the radio
    r.dataFrame();
    r.pass();
    CHECK(r.family.kept + r.family.turnedDown == before && r.ring->count == 0u && r.ring->late >= 1u);
    CHECK(gPanics == 0);
    if (comesBack) {
      for (uint32_t i = 0; i < PianoAwdlQueues::kQueues; ++i) r.queue(i)->held = true;
      r.queues.enableQueues();
      r.sync(1u);
      r.family.awdlOn = true;
      const uint32_t kept = r.family.kept;
      r.actionFrame();
      r.dataFrame();
      r.send(2u);
      const uint32_t taken = r.queue(kRxComplete)->taken;
      r.pass();
      CHECK(r.family.kept == kept + 1u && r.queue(kRxComplete)->taken == taken + 1u);
      const auto s = r.queues.statistics();
      CHECK(s.txAccepted == s.txCompleted);   // what waited for the queues went back first
      CHECK(r.queue(kTxSubmit)->pool->out == 0 && r.queue(kRxSubmit)->pool->out == 0);
    }
    IOSkywalkPacketBufferPool *tx = r.queues.txPool(), *rx = r.queues.rxPool();
    tx->retain();
    rx->retain();
    (void)r.queues.close();   // an error only says that packets had to be given back without the completion queue
    CHECK(tx->out == 0 && rx->out == 0 && r.loop->sources.empty());
    tx->release();
    rx->release();
  }
  CHECK(gHostObjects == 0 && gPanics == 0);
}

// The report's case, with the packet pool our interface gave the family up to v1.3.7, and without one.
void testTurnedDownFrame(bool pool, bool queueFull)
{
  gPanics = 0;
  {
    Rig r;
    if (pool) CHECK(skywalkAllocPacket(r.queues.txPool(), 1u, &r.family.monitorPacket, 0u) == kIOReturnSuccess);
    if (queueFull) r.family.room = 0; else r.family.awdlOn = false;   // the family switches AWDL off before it tells us
    r.actionFrame();
    r.pass();
    CHECK(r.family.turnedDown == 1u);
    CHECK(gPanics == (pool ? 1 : 0));
    (void)r.queues.close();
  }
  gPanics = 0;
}

}  // namespace

int main()
{
  for (const bool full : {false, true}) {
    testTurnedDownFrame(true, full);
    testTurnedDownFrame(false, full);
  }
  int order[kSteps];
  for (int i = 0; i < kSteps; ++i) order[i] = i;
  unsigned runs = 0;
  do {
    for (int ending = 0; ending < kEndings; ++ending, ++runs) run(order, ending, (runs / kEndings + ending) % 2 != 0);
  } while (std::next_permutation(order, order + kSteps));
  CHECK(runs == 5040u * kEndings);
  printf("awdl_teardown_host: PASS (%u teardowns)\n", runs);
  return 0;
}
