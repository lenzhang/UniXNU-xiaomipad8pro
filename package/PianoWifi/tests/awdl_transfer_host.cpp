// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The event builders follow awdl_bridge_host.cpp: Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// AirDrop's data in both directions beside a station transfer, across a sleep: the bridge, the rings and PianoWifi.cpp's own receive
// turn (tests/awdl_transfer_sources.py), with the firmware, the access point and the other devices as synthetic stand-ins. The radio
// does not learn whose Apple Account a device is on. What differs is how long a device stays: one's own stays, somebody else's
// comes, leaves and comes back under a new address.
//   python3 awdl_transfer_sources.py $T/awdl_transfer.inc && c++ -std=c++20 -Wall -Wextra -Werror -I.. -I$T awdl_transfer_host.cpp
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <vector>
#include "WifiAwdlBridge.h"
#include "WifiMsix.h"

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { if (++failures <= 30) std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

using Bytes = std::vector<uint8_t>;
static const uint8_t kOwn[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04}, kAp[6] = {0x02, 0x52, 0xa1, 0x10, 0x20, 0x30},
                     kStranger[6] = {0x02, 0x99, 0x01, 0x02, 0x03, 0x04};
constexpr uint32_t kBlocks = 160, kBlockBytes = 1400;   // a file of 224 000 bytes each way with each device

static void put(uint8_t *at, uint32_t v) { dpdetail::put32(at, v); }
static uint64_t hashOf(const std::map<uint32_t, Bytes> &file)
{
  uint64_t h = 0xcbf29ce484222325ull;
  for (const auto &[seq, block] : file) {
    h = (h ^ seq) * 0x100000001b3ull;
    for (uint8_t b : block) h = (h ^ b) * 0x100000001b3ull;
  }
  return h;
}

// ---- what the driver's receive turn names
static WifiAwdlBridge *gAwdlBridge;
static Dp gDp;
static std::map<uint32_t, uint32_t> regs;
static ChipIo gChipIo{nullptr, [](void *, uint32_t a) { return regs[a]; }, [](void *, uint32_t a, uint32_t v) { regs[a] = v; }};
static Msix gMsix;
static struct { bool live = true; DpRxExceptions rxExceptions; } gL8;
static struct { bool authorized = true, rsn = true; uint8_t bssid[6]; } gSta;
static struct { uint8_t vdevMac[6]; } gLink;
static struct { uint32_t retiredCount = 0; } gRxPool;
static void rxFlushLoans() {}
static void rxRefillPacketPool() {}
static bool radioStopping() { return false; }

struct Device {   // another Apple device, its whole network stack included
  uint8_t mac[6];
  uint8_t tag;
  bool here = false;
  uint16_t seq = 0;
  std::map<uint32_t, Bytes> sends{}, got{};          // its file for us, and what it has of ours
  std::map<uint32_t, uint64_t> asked{};            // our block: when it was last given to the bridge
};

struct World {
  static constexpr uint32_t kBytes = 32u << 20;
  uint8_t *memory = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, kBytes));
  uint8_t *packets = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, 4u << 20));
  Arena arena;
  HttRx rx;
  WifiAwdlBridge *bridge = new WifiAwdlBridge();
  AwdlBridgeIo io{};
  uint64_t t = 1000;
  std::vector<uint32_t> commands;
  uint8_t filter = 0;
  std::set<uint32_t> sent;                          // the data commands the air has taken
  uint32_t attempts = 0, links = 0;
  std::map<uint32_t, Bytes> ours[2], fromDevice[2];
  Device device[2] = {{{0x02, 0xaa, 0, 0, 0, 0x01}, 1}, {{0x02, 0xbb, 0, 0, 0, 0x01}, 2}};
  uint32_t apSent = 0, apGot = 0, foreign = 0;
  bool apInOrder = true;
  uint32_t duplicateRx = 0;

  World()
  {
    std::memset(memory, 0, kBytes);
    std::memset(packets, 0, 4u << 20);
    arenaInit(arena, memory, 0x20000000ull, kBytes);
    CHECK(httPlan(rx, arena, true));
    for (uint32_t i = 0; i + 1 < kRxRefillEntries; ++i) {
      rx.refillVa[i] = packets + i * kRxBufferBytes;
      rx.refillBus[i] = 0x200000000ull + i * kRxBufferBytes;
    }
    httFill(rx);
    for (HttRing &r : rx.ring) r.announced = true;
    CHECK(dpPlan(gDp, arena, &rx));
    dpProgram(gDp, gChipIo);
    CHECK(bridge->initDma(arena));
    gAwdlBridge = bridge;
    macCopy(gSta.bssid, kAp);
    macCopy(gLink.vdevMac, kOwn);
    io.ctx = this;
    io.sendWmi = [](void *c, const uint8_t *p, uint32_t) {
      static_cast<World *>(c)->commands.push_back(wmiGet(p, 0));
      return 1;
    };
    io.setRxFilter = [](void *c, uint32_t radio, bool on) {
      auto &filter = static_cast<World *>(c)->filter;
      filter = uint8_t(on ? filter | 1u << radio : filter & ~(1u << radio));
      return true;
    };
    io.onRxData = [](void *c, const piano_wifi_awdl_rx_data *meta, const uint8_t *p, uint32_t n) {
      static_cast<World *>(c)->received(*meta, p, n);
    };
    for (unsigned d = 0; d < 2; ++d)
      for (uint32_t i = 0; i < kBlocks; ++i) {
        ours[d][i] = block(d, 0, i);
        device[d].sends[i] = block(d, 1, i);
      }
  }
  ~World()
  {
    delete bridge;
    std::free(packets);
    std::free(memory);
  }

  static Bytes block(unsigned d, unsigned direction, uint32_t i)
  {
    Bytes b(kBlockBytes - (i % 7));
    b[0] = uint8_t(d);
    std::memcpy(b.data() + 1, &i, 4);
    uint32_t x = 1 + i + 1000 * d + 100000 * direction;
    for (size_t at = 5; at < b.size(); ++at) b[at] = uint8_t((x = x * 1103515245u + 12345u) >> 16);
    return b;
  }

  void received(const piano_wifi_awdl_rx_data &meta, const uint8_t *p, uint32_t n)
  {
    CHECK(meta.ether_type == 0x86dd && n > 5 && p[0] < 2 && macEquals(meta.src_mac, device[p[0]].mac));
    uint32_t i;
    std::memcpy(&i, p + 1, 4);
    duplicateRx += !fromDevice[p[0]].emplace(i, Bytes(p, p + n)).second;
  }

  // ---- the chip
  uint32_t take()
  {
    HttRing &r = rx.ring[kHttRefill];
    if (*r.tail == *r.head) { std::printf("FAIL: the refill ring ran dry\n"); std::exit(1); }
    const uint32_t tail = *r.tail / r.entryWords;
    const uint32_t cookie = dpdetail::cookieOf(r.va + tail * r.entryWords * 4);
    *r.tail = (tail + 1) % r.entries * r.entryWords;
    return cookie;
  }
  // One buffer of an MSDU. mpdu_start is in the first one, msdu_end in the last.
  uint32_t fill(const uint8_t *p, uint32_t n, bool first, bool last, uint32_t total, uint32_t decap, const uint8_t *ra, const uint8_t *ta,
                uint32_t info4)
  {
    const uint32_t cookie = take();
    uint8_t *va = rx.refillVa[httRefillIndex(cookie)];
    std::memset(va, 0, kRxDescBytes);
    if (first) {
      put(va + kRxDescMpduInfo4, kRxDescCoreAddrValid | info4);
      put(va + kRxDescMpduInfo3, kRxDescAstValid);
      va[kRxDescPeerId] = 9;
      macCopy(va + kRxDescAddr1, ra);
      macCopy(va + kRxDescAddr2, ta);
      macCopy(va + kRxDescAddr3, info4 & kRxDescMpduFromDs ? kAp : kAwdlDefaultBssid);
    }
    const uint32_t info5 = (first ? kRxDescFirstMsdu : 0) | (last ? kRxDescLastMsdu : 0);
    va[kRxDescInfo5] = uint8_t(info5);
    va[kRxDescInfo5 + 1] = uint8_t(info5 >> 8);
    if (last) {
      put(va + kRxDescInfo14, kRxDescMsduDone);
      put(va + kRxDescInfo10, total);
      put(va + kRxDescInfo11, decap << kRxDescDecapShift);
    }
    std::memcpy(va + kRxDescBytes, p, n);
    return cookie;
  }
  void toReo(const Bytes &f, const uint8_t *ra, const uint8_t *ta, uint32_t info4)
  {
    const uint32_t cookie = fill(f.data(), uint32_t(f.size()), true, true, uint32_t(f.size()), kRxDecapEthernet, ra, ta, info4);
    uint8_t *e = gDp.reo.va + *gDp.reo.theirs * 4;
    std::memset(e, 0, gDp.reo.words * 4);
    httdetail::putBuffer(e, rx.refillBus[httRefillIndex(cookie)], rx.rbm, cookie);
    put(e + 16, kDpMsduFirst | kDpMsduLast | uint32_t(f.size()) << kDpMsduLenShift);
    *gDp.reo.theirs = (*gDp.reo.theirs / gDp.reo.words + 1) % gDp.reo.entries * gDp.reo.words;
  }
  void toErrDst(const Bytes &mpdu, const uint8_t *ra, const uint8_t *ta)
  {
    const uint32_t link = links++ % gDp.linkDescs;
    uint8_t *l = gDp.linkVa + link * kDpLinkDescBytes;
    std::memset(l, 0, kDpLinkDescBytes);
    const uint32_t cap = kRxBufferBytes - kRxDescBytes, total = uint32_t(mpdu.size());
    uint32_t count = 0;
    for (uint32_t at = 0; at < total; at += cap, ++count) {
      const uint32_t n = total - at < cap ? total - at : cap;
      const bool first = !at, last = at + n == total;
      const uint32_t cookie = fill(mpdu.data() + at, n, first, last, total, kRxDecapRaw, ra, ta, 0);
      uint8_t *info = l + kDpLinkMsduAt + count * kDpLinkMsduBytes;
      httdetail::putBuffer(info, rx.refillBus[httRefillIndex(cookie)], rx.rbm, cookie);
      put(info + kDpLinkMsduInfoAt, (first ? kDpMsduFirst : 0) | (last ? kDpMsduLast : kDpMsduContinuation));
    }
    HttRing &r = rx.ring[kHttErrDst];
    const uint32_t slot = *r.head / r.entryWords;
    uint8_t *e = r.va + slot * r.entryWords * 4;
    std::memset(e, 0, r.entryWords * 4);
    httdetail::putBuffer(e, gDp.linkBus + link * kDpLinkDescBytes, kDpRbmIdleDescDev0, link);
    put(e + 8, count);
    put(e + 24, 1);
    *r.head = (slot + 1) % r.entries * r.entryWords;
  }

  // ---- the firmware's events
  void event(uint32_t id, uint32_t tag, std::initializer_list<uint32_t> words)
  {
    uint8_t ev[96] = {};
    WmiWriter w;
    wmiBegin(w, ev, sizeof ev, id);
    uint8_t *p = wmiStruct(w, tag, uint32_t(words.size()));
    uint32_t i = 0;
    for (uint32_t v : words) wmiPut(p, i++, v);
    const uint32_t n = wmiEnd(w);
    CHECK(bridge->onWmiEvent(id, ev + 4, n - 4, t * 1000, &io, t));
  }
  void bssPeer(bool gone)
  {
    HttPeerMap &p = rx.peer[rx.peerEvents % kHttPeerMapsKept];
    p = HttPeerMap{};
    p.unmapped = gone;
    p.vdevId = kAwdlVdevId;
    p.peerId = 10;
    p.hasSearch = !gone;
    macCopy(p.mac, kAwdlDefaultBssid);
    ++rx.peerEvents;
  }
  void action(const uint8_t *from)
  {
    uint8_t ev[256] = {};
    WmiWriter w;
    wmiBegin(w, ev, sizeof ev, kWmiEvtMgmtRx);
    uint8_t *h = wmiStruct(w, kWmiTagMgmtRxHeader, 17);
    wmiPut(h, 0, 149);
    wmiPut(h, 4, 48);
    wmiPut(h, 16, 5745);
    uint8_t *f = wmiTlv(w, kWmiTagArrayByte, 48);
    f[0] = 0xd0;
    macCopy(f + 10, from);
    const uint8_t vendor[] = {kAwdlActionCategoryVendor, 0x00, 0x17, 0xf2, kAwdlActionType, kAwdlActionVersion, kAwdlActionSubtypePsf};
    std::memcpy(f + 24, vendor, sizeof vendor);
    const uint32_t n = wmiEnd(w);
    CHECK(bridge->onWmiEvent(kWmiEvtMgmtRx, ev + 4, n - 4, t * 1000, &io, t));
  }
  void complete(uint32_t desc, uint32_t status) { event(kWmiEvtMgmtTxCompletion, kWmiTagMgmtTxComplEvent, {desc, status, 0, 0, 0}); }

  void step()
  {
    ++t;
    bridge->step(io, t, t * 1000, &rx);
  }
  void until(AwdlState want)
  {
    for (int i = 0; i < 24 && bridge->state != want; ++i) step();
    CHECK(bridge->state == want);
  }
  void enable()
  {
    piano_wifi_awdl_config c{};
    c.enabled = c.sync_enabled = 1;
    c.master_channel = 149;
    c.bw_mhz = 80;
    macCopy(c.self_mac, kOwn);
    macCopy(c.bssid, kAwdlDefaultBssid);
    bridge->setRadioReady(true, 2, 0);
    bridge->setDesiredConfig(c);
    until(AwdlState::WaitingBssMap);
    bssPeer(false);
    until(AwdlState::WaitingStartResp);
    event(kWmiEvtVdevStartResp, kWmiTagVdevStartRespEvent, {kAwdlVdevId, 0, 0, 0, 0, 0});
    until(AwdlState::Running);
  }
  void sleep()
  {
    bridge->beginShutdown(t, 200);
    until(AwdlState::WaitingTeardownStop);
    event(kWmiEvtVdevStopped, kWmiTagVdevStoppedEvent, {kAwdlVdevId});
    until(AwdlState::TeardownBssPeer);
    step();
    step();
    bssPeer(true);
    uint32_t mac[2] = {};
    std::memcpy(mac, kAwdlDefaultBssid, 6);
    event(kWmiEvtPeerDeleteResp, kWmiTagPeerDeleteRespEvent, {kAwdlVdevId, mac[0], mac[1]});
    until(AwdlState::WaitingTeardownDelete);
    event(kWmiEvtVdevDeleteResp, kWmiTagVdevDeleteRespEvent, {kAwdlVdevId});
    until(AwdlState::Off);
  }

  void arrive(unsigned d, uint8_t address)
  {
    device[d].mac[5] = address;
    device[d].here = true;
    CHECK(bridge->enqueuePeerCmd(true, device[d].mac, 0));
    action(device[d].mac);
  }
  void leave(unsigned d)
  {
    device[d].here = false;
    CHECK(bridge->enqueuePeerCmd(false, device[d].mac, 0));
  }

  // ---- the air: our data frames to a device that is there, one in seven lost at its first attempt
  void air()
  {
    for (auto &s : bridge->mgmtSlots) {
      if (!s.busy || s.retryWait || !awdlIsDataDesc(s.descId) || !sent.insert(s.descId).second) continue;
      const bool retried = s.dma.va[1] & 0x08;
      Device *to = nullptr;
      for (Device &d : device)
        if (d.here && macEquals(s.dma.va + 4, d.mac)) to = &d;
      if (!to || (!retried && ++attempts % 7 == 0)) {
        complete(s.descId, 3);
        continue;
      }
      AwdlRxFilter f;
      f.enabled = true;
      macCopy(f.selfMac, to->mac);
      macCopy(f.bssid, kAwdlDefaultBssid);
      DpRxMeta meta;
      meta.decap = kRxDecapNativeWifi;
      const bool matched = awdlForEachRxData(meta, s.dma.va, s.frameLen, f, [&](const AwdlRxData &v) {
        CHECK(macEquals(v.srcMac, kOwn) && v.etherType == 0x86dd && v.payload[0] == to - device);
        uint32_t i;
        std::memcpy(&i, v.payload + 1, 4);
        to->got.emplace(i, Bytes(v.payload, v.payload + v.payloadLen));
      });
      CHECK(matched);
      complete(s.descId, kWmiMgmtTxStatusOk);
    }
  }
  // A device sends two blocks as one A-MSDU, which takes two of our buffers.
  void deviceSends(Device &d)
  {
    std::vector<const Bytes *> two;
    for (const auto &[i, b] : d.sends)
      if (!fromDevice[&d - device].count(i) && two.size() < 2) two.push_back(&b);
    if (two.empty()) return;
    Bytes f(26);
    f[0] = 0x88;
    macCopy(f.data() + 4, kOwn);
    macCopy(f.data() + 10, d.mac);
    macCopy(f.data() + 16, kAwdlDefaultBssid);
    f[24] = 0x80;
    for (const Bytes *b : two) {
      while ((f.size() - 26) & 3) f.push_back(0);
      const size_t at = f.size();
      const uint32_t n = kAwdlSnapAndDataBytes + uint32_t(b->size());
      f.resize(at + 14 + kAwdlSnapAndDataBytes);
      macCopy(f.data() + at, kOwn);
      macCopy(f.data() + at + 6, d.mac);
      f[at + 12] = uint8_t(n >> 8);
      f[at + 13] = uint8_t(n);
      std::memcpy(f.data() + at + 14, kAwdlAppleSnap, sizeof kAwdlAppleSnap);
      f[at + 22] = 0x03;
      f[at + 23] = 0x04;
      f[at + 24] = uint8_t(d.seq);
      f[at + 25] = uint8_t(d.seq++ >> 8);
      f[at + 28] = 0x86;
      f[at + 29] = 0xdd;
      f.insert(f.end(), b->begin(), b->end());
    }
    f.resize(f.size() + 4);   // the check sequence
    toErrDst(f, kOwn, d.mac);
  }
  void station()
  {
    Bytes f(1514, uint8_t(apSent));
    macCopy(f.data(), kOwn);
    macCopy(f.data() + 6, kAp);
    f[12] = 0x08;
    f[13] = 0x00;
    std::memcpy(f.data() + 14, &apSent, 4);
    ++apSent;
    toReo(f, kOwn, kAp, kRxDescMpduFromDs | kRxDescMpduEncrypted);
    if (!filter) return;
    // What the opened selection lets in besides: the network's traffic to somebody else, and another network's to our address.
    std::memset(f.data() + 14, 0xee, 4);
    toReo(f, kStranger, kAp, kRxDescMpduFromDs | kRxDescMpduEncrypted);
    toReo(f, kOwn, kStranger, kRxDescMpduFromDs | kRxDescMpduEncrypted);
    toReo(f, kOwn, kAp, kRxDescMpduFromDs);   // not encrypted, on a protected network
    foreign += 3;
  }

  // PianoWifi.cpp's receive turn.
  void receiveTurn()
  {
    const bool rxDiagnostics = false, stopping = false;
    auto awdlBridgeIo = [&]() -> const AwdlBridgeIo & { return io; };
    auto observe = [](const uint8_t *, uint16_t, const uint8_t *, uint32_t) {};
    auto deliver = [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
      uint32_t i;
      std::memcpy(&i, frame + 14, 4);
      apInOrder = apInOrder && kind == kDpRxEthernet && length == 1514 && i == apGot;
      ++apGot;
    };
#include "awdl_transfer.inc"
    CHECK(!reapAgain);
    *gDp.linkReturn.theirs = gDp.linkReturn.ours * gDp.linkReturn.words;   // the firmware takes its link descriptors back
  }

  void turn()
  {
    for (unsigned d = 0; d < 2; ++d) {
      Device &to = device[d];
      if (!to.here || bridge->state != AwdlState::Running) continue;
      for (const auto &[i, b] : ours[d]) {   // the network stack's part: a block nobody acknowledged goes again after 400 ms
        if (bridge->dataCount >= 6) break;
        if (to.got.count(i) || (to.asked.count(i) && t < to.asked[i] + 400)) continue;
        CHECK(bridge->enqueueData(to.mac, 0x86dd, b.data(), uint32_t(b.size())));
        to.asked[i] = t;
      }
    }
    step();
    air();
    station();
    if (filter == 3)
      for (Device &d : device)
        if (d.here) deviceSends(d);
    receiveTurn();
  }
  bool done(unsigned d) const { return device[d].got.size() == kBlocks && fromDevice[d].size() == kBlocks; }
};

int main()
{
  World w;
  // The station alone: nothing of AWDL is on, and what nobody opened is not there.
  for (int i = 0; i < 50; ++i) w.turn();
  CHECK(w.filter == 0 && !w.rx.errDstOwnedByDp && w.apGot == w.apSent);

  w.enable();
  w.turn();
  CHECK(w.filter == 0);   // nobody heard yet: the data selection stays closed
  w.arrive(0, 0x01);
  for (int i = 0; i < 25; ++i) w.turn();
  CHECK(w.filter == 3 && !w.fromDevice[0].empty() && !w.device[0].got.empty());
  w.arrive(1, 0x01);
  for (int i = 0; i < 25; ++i) w.turn();
  w.leave(1);   // in the middle of both files
  const size_t kept = w.fromDevice[1].size();
  CHECK(kept && !w.done(1) && w.device[0].here);
  for (int i = 0; i < 10; ++i) w.turn();
  CHECK(w.fromDevice[1].size() == kept);

  // Sleep in the middle of the first device's files.
  CHECK(!w.done(0));
  w.sleep();
  CHECK(w.filter == 0 && !w.bridge->dataWmiInFlight && !w.bridge->mgmtInFlight);
  w.receiveTurn();
  CHECK(!w.rx.errDstOwnedByDp);
  for (int i = 0; i < 10; ++i) w.turn();   // the station's data path alone again
  CHECK(w.apGot == w.apSent);

  // Wake: the first device is still there, the other one is back under another address.
  w.enable();
  w.arrive(0, 0x01);
  w.arrive(1, 0x77);
  for (int i = 0; i < 6000 && !(w.done(0) && w.done(1)); ++i) w.turn();
  for (unsigned d = 0; d < 2; ++d) {
    CHECK(w.done(d));
    CHECK(hashOf(w.device[d].got) == hashOf(w.ours[d]) && w.device[d].got == w.ours[d]);
    CHECK(hashOf(w.fromDevice[d]) == hashOf(w.device[d].sends) && w.fromDevice[d] == w.device[d].sends);
  }
  CHECK(w.bridge->txDataRetries && w.bridge->rxAmsduSubframes >= 2 * kBlocks);
  // The station's transfer went on beside it: every frame once, in order, and nobody else's.
  CHECK(w.apInOrder && w.apGot == w.apSent && w.foreign);
  CHECK(gDp.exceptionLinksReturned == w.links && gDp.st.errDstCoalesced && !gDp.st.errDstForeign);
  // Every receive buffer is back with the chip: more frames than there are buffers find one.
  for (uint32_t i = 0; i < kRxRefillEntries; ++i) w.turn();
  CHECK(w.apInOrder && w.apGot == w.apSent);
  if (failures) {
    std::printf("awdl_transfer_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("awdl_transfer_host: all passed (2 devices, 4 files of %u blocks, %u station frames beside them, %u foreign ones refused, "
              "%u A-MSDUs over two buffers, %u retries, a sleep)\n", kBlocks, w.apGot, w.foreign, w.links, w.bridge->txDataRetries);
  return 0;
}
