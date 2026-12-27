// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of dpPollAwdlMo's MSDUs over several buffers (WifiDp.h): put together byte for byte, refused when a part is wrong,
// and every buffer and link given back either way. Synthetic data only.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include awdl_mo_host.cpp ../awdl/nw_awdl_proto.c ../awdl/nw_p2p_awdl.c
#include "wifi_rx_model.h"
#include "WifiAwdlEngine.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)
using Bytes = std::vector<uint8_t>;

static void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}

struct Ring {
  uint8_t *memory = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, 12u << 20));
  HttRx rx;
  Dp dp;
  ChipIo io{nullptr, [](void *, uint32_t) { return 0u; }, [](void *, uint32_t, uint32_t) {}};
  DpAwdlMoStats st;
  std::vector<Bytes> got;
  bool active = true;
  uint32_t cookie = 0, slot = 0;

  Ring()
  {
    Arena arena;
    arenaInit(arena, memory, 0x3000'0000ull, 12u << 20);
    CHECK(httPlan(rx, arena, true) && wifi_test::allocateRefill(rx, arena));
    httFill(rx);
    for (auto &r : rx.ring) r.announced = true;
    rx.moOwned = true;
    *rx.ring[kHttRefill].tail = 200 * rx.ring[kHttRefill].entryWords;
    CHECK(dpPlan(dp, arena, &rx));
    dpProgram(dp, io);
  }
  ~Ring() { std::free(memory); }

  // What the chip leaves: the payload after each descriptor, the padding in the first buffer, the finished fields in the last.
  uint32_t fill(const Bytes &msdu, uint32_t pad, uint32_t info13 = 0, bool done = true, uint32_t length = 0)
  {
    const uint32_t first = cookie;
    for (size_t at = 0, room = kDpAwdlMoPayload - pad, skip = pad; at < msdu.size() || cookie == first;
         room = kDpAwdlMoPayload, skip = 0) {
      const size_t n = msdu.size() - at < room ? msdu.size() - at : room;
      uint8_t *va = rx.refillVa[cookie++];
      std::memset(va, 0xee, kRxBufferBytes);
      std::memset(va, 0, kRxDescBytes);
      std::memcpy(va + kRxDescBytes + skip, msdu.data() + at, n);
      at += n;
      if (at < msdu.size()) continue;
      const uint32_t info5 = (pad & kRxDescL3PadMask) << kRxDescL3PadShift | kRxDescFirstMsdu | kRxDescLastMsdu;
      va[kRxDescInfo5] = uint8_t(info5);
      va[kRxDescInfo5 + 1] = uint8_t(info5 >> 8);
      put32(va + kRxDescInfo10, length ? length : uint32_t(msdu.size()));
      put32(va + kRxDescInfo11, kRxDecapNativeWifi << kRxDescDecapShift);
      put32(va + kRxDescInfo13, info13);
      put32(va + kRxDescInfo14, done ? kRxDescMsduDone : 0);
    }
    return cookie - first;
  }

  // One MPDU of `buffers` buffers from cookie `first` in as many link descriptors as they need; buffer `bad` has a wrong address.
  void entry(uint32_t first, uint32_t buffers, uint32_t link, uint32_t bad = ~0u)
  {
    HttRing &err = rx.ring[kHttErrDst];
    uint8_t *e = err.va + slot++ * err.entryWords * 4;
    std::memset(e, 0, err.entryWords * 4);
    httdetail::putBuffer(e, dp.linkBus + link * kDpLinkDescBytes, kDpRbmIdleDescDev0, link);
    put32(e + 8, 1);
    for (uint32_t i = 0; i < buffers; ++i) {
      uint8_t *l = dp.linkVa + (link + i / kDpMsdusPerLink) * kDpLinkDescBytes;
      if (i % kDpMsdusPerLink == 0) {
        std::memset(l, 0, kDpLinkDescBytes);
        if (i + kDpMsdusPerLink < buffers)
          httdetail::putBuffer(l + 4, dp.linkBus + (link + i / kDpMsdusPerLink + 1) * kDpLinkDescBytes, kDpRbmIdleDescDev0,
                               link + i / kDpMsdusPerLink + 1);
      }
      uint8_t *info = l + kDpLinkMsduAt + i % kDpMsdusPerLink * kDpLinkMsduBytes;
      httdetail::putBuffer(info, rx.refillBus[first + i] + (i == bad ? 2048 : 0), kRxBufRbmSw1, first + i);
      put32(info + 8, i + 1 < buffers ? kDpMsduContinuation : kDpMsduLast);
    }
    *err.head = slot * err.entryWords;
  }

  void poll()
  {
    dpPollAwdlMo(dp, io, st, active, nullptr, 5220, 1000000, nullptr,
                 [](const uint8_t *, uint32_t, bool, int8_t, uint32_t, uint64_t) { CHECK(false); return false; },
                 [&](const uint8_t *p, uint32_t n, bool raw, int8_t, uint32_t, uint64_t) {
                   CHECK(!raw);
                   got.emplace_back(p, p + n);
                   return true;
                 },
                 [](uint32_t, const uint8_t *, uint32_t) { CHECK(false); });
  }
};

static Bytes data(size_t n)
{
  Bytes b(n);
  for (size_t i = 0; i < n; ++i) b[i] = uint8_t(i * 7 + (i >> 8));
  b[0] = 0x88;
  b[1] = 0;
  return b;
}

int main()
{
  auto r = std::make_unique<Ring>();
  uint32_t link = 0, buffers = 0;
  auto send = [&](const Bytes &m, uint32_t pad, uint32_t info13 = 0, bool done = true, uint32_t length = 0, uint32_t bad = ~0u) {
    const uint32_t first = r->cookie, n = r->fill(m, pad, info13, done, length);
    r->entry(first, n, link, bad);
    link += (n + kDpMsdusPerLink - 1) / kDpMsdusPerLink;
    buffers += n;
    const size_t before = r->got.size();
    r->poll();
    return r->got.size() == before + 1 && r->got.back() == m;
  };
  constexpr uint32_t part = kDpAwdlMoPayload;
  // One buffer, two (an A-MSDU of two full packets), exact fits, and five, the most.
  CHECK(send(data(1000), 2) && send(data(3090), 2) && send(data(part - 2), 2) && send(data(part - 1), 2) && send(data(2 * part), 0));
  CHECK(send(data(5 * part - 2), 2) && send(data(5 * part), 0));
  const uint32_t dropped = r->st.errDropped;
  CHECK(!dropped && r->st.errDataDelivered == 7);
  // Six, one that never finished, one with an error, a length its buffers cannot have (either way), and one that lost a buffer.
  CHECK(!send(data(5 * part + 1), 0) && !send(data(3090), 2, 0, false) && !send(data(3090), 2, 1u << 31));
  CHECK(!send(data(3090), 2, 0, true, part - 2) && !send(data(3090), 2, 0, true, 2 * part));
  CHECK(r->st.errDropped == dropped + 5);
  CHECK(!send(data(4000), 2, 0, true, 0, 0) && !send(data(4000), 2, 0, true, 0, 1) && !send(data(4000), 2, 0, true, 0, 2));
  CHECK(r->st.errBadCookie == 3);
  // Management over two buffers is no AWDL action frame. The next frame is whole again.
  Bytes management = data(3000);
  management[0] = 0xd0;
  CHECK(!send(management, 2) && send(data(3090), 2) && send(data(200), 0));
  r->active = false;
  CHECK(!send(data(3090), 2));
  CHECK(r->st.errRecycled == buffers - 3 && r->st.errLinksReturned == link && !r->st.errLinkForeign);

  // Through the engine: both packets of an A-MSDU over two buffers reach awdl0.
  alignas(2048) static uint8_t window[65536];
  auto e = std::make_unique<AwdlEngine>();
  const uint8_t own[6] = {2, 1, 2, 3, 4, 5}, peer[6] = {2, 6, 7, 8, 9, 10};
  Arena arena;
  arenaInit(arena, window, 0x4000000u, sizeof window);
  auto ok = [](void *, const uint8_t *, uint32_t) { return 1; };
  CHECK(e->begin({nullptr, ok, ok, nullptr}, own, 2, arena));
  AwdlSettings s;
  s.configure(1, 1, own);
  e->apply(s, "US", 1000);
  Bytes m(26, 0);
  m[0] = 0x88;
  std::memcpy(&m[4], own, 6);
  std::memcpy(&m[10], peer, 6);
  std::memcpy(&m[16], nw_awdl_default_bssid, 6);
  m[24] = 0x80;
  for (unsigned i = 0; i < 2; ++i) {
    m.insert(m.end(), own, own + 6);
    m.insert(m.end(), peer, peer + 6);
    const uint8_t head[] = {1516 >> 8, 1516 & 255, 0xaa, 0xaa, 3, 0, 0x17, 0xf2, 8, 0, 3, 4, 0, 0, 0, 0, 0x86, 0xdd};
    m.insert(m.end(), head, head + sizeof head);
    m.insert(m.end(), 1500, uint8_t(0x60 + i));
    while (!i && (m.size() - 26) % 4) m.push_back(0);
  }
  r->active = true;
  CHECK(send(m, 2));
  pw_awdl_events ev = {};
  unsigned packets = 0;
  ev.ctx = &packets;
  ev.data_rx = [](void *ctx, const uint8_t *eth, size_t len) {
    auto &n = *static_cast<unsigned *>(ctx);
    CHECK(len == 1514 && eth[14] == 0x60 + n && eth[1513] == 0x60 + n);
    ++n;
  };
  CHECK(e->receiveData(r->got.back().data(), uint32_t(r->got.back().size()), false, 1001000, ev) && packets == 2);
  nw_awdl_rx_hook_unbind(&e->rx);
  std::printf("awdl_mo_host: %s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
