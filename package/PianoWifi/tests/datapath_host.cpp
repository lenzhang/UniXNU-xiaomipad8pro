// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host replay of PianoWifi's data path (WifiDp.h, WifiHtt.h, WifiRxPool.h) against a model that takes its receive buffers from
// the refill ring and its frames from the TCL ring, as the chip does:
//   - the A-MSDU rules (DpRxMpdu), each against the attack or the fault it is for;
//   - a station transfer of lone and aggregated MSDUs, split over polls at any subframe, two rings interleaved, delivered by copy
//     and by loan with the page allocator failing on and off: every payload whole (a hash of the stream) and in order, every page
//     owned by one side at a time and returned once;
//   - the checksum engines: asked for by the packet that needs one and by no other, and a received frame called good only when the
//     chip read all of it;
//   - transmit completions out of order, doubled, late after a stop, and late after their slot went to another packet.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. datapath_host.cpp
#include "WifiDp.h"
#include "WifiRxPool.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <vector>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { if (++failures <= 40) std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

using Bytes = std::vector<uint8_t>;
static const uint8_t kOwn[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04}, kAp[6] = {0x02, 0x52, 0xa1, 0x10, 0x20, 0x30},
                     kOther[6] = {0x02, 0x99, 0x01, 0x02, 0x03, 0x04}, kGroup[6] = {0x01, 0, 0x5e, 0, 0, 0xfb},
                     kPae[6] = {0x01, 0x80, 0xc2, 0, 0, 0x03}, kLlc[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
constexpr uint32_t kFirst = 1, kLast = 2, kLone = 3;

static void put(uint8_t *at, uint32_t v) { dpdetail::put32(at, v); }

struct Hash {
  uint64_t value = 0xcbf29ce484222325ull, frames = 0, bytes = 0;
  void add(const uint8_t *p, uint32_t n)
  {
    for (unsigned i = 0; i < 4; ++i) value = (value ^ uint8_t(n >> (8 * i))) * 0x100000001b3ull;
    for (uint32_t i = 0; i < n; ++i) value = (value ^ p[i]) * 0x100000001b3ull;
    ++frames;
    bytes += n;
  }
  bool operator==(const Hash &o) const { return value == o.value && frames == o.frames && bytes == o.bytes; }
};

static Bytes frameTo(const uint8_t *da, uint32_t payload, uint8_t fill, uint16_t type = 0x0800, const uint8_t *sa = kAp)
{
  Bytes f(14 + payload, fill);
  std::memcpy(f.data(), da, 6);
  std::memcpy(f.data() + 6, sa, 6);
  f[12] = uint8_t(type >> 8);
  f[13] = uint8_t(type);
  return f;
}

// One MSDU as the chip leaves it. `place` is its place in the MPDU. mpdu_start belongs to the first MSDU alone: a later one's
// buffer keeps whatever an older frame left there, here another station's.
struct Msdu {
  Bytes frame;
  uint32_t place = kLone, info13 = 0;
  const uint8_t *ra = kOwn;
  bool amsdu = false, done = true, continues = false;
  uint32_t decap = kRxDecapEthernet, info11 = 0;
  uint16_t seq = 0, info7 = 0;
};

struct Rig {
  static constexpr uint32_t kBytes = 12u << 20;
  uint8_t *memory = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, kBytes));
  Arena arena;
  HttRx rx;
  Dp dp;
  std::map<uint32_t, uint32_t> regs;
  ChipIo io{this, [](void *c, uint32_t a) { return static_cast<Rig *>(c)->regs[a]; },
            [](void *c, uint32_t a, uint32_t v) { static_cast<Rig *>(c)->regs[a] = v; }};
  std::map<uint64_t, uint8_t *> page;   // what the chip reaches through a bus address: a missing one is a DMA fault
  std::set<uint64_t> inFlight;          // receive buffers the chip has taken and not completed

  Rig()
  {
    std::memset(memory, 0, kBytes);
    arenaInit(arena, memory, 0x20000000ull, kBytes);
    CHECK(httPlan(rx, arena, true));
    for (uint32_t i = 0; i < kRxRefillEntries - 1; ++i) {
      rx.refillVa[i] = arenaAllocDpPayload(arena, kRxBufferBytes, &rx.refillBus[i]);
      page[rx.refillBus[i]] = rx.refillVa[i];
    }
    httFill(rx);
    for (HttRing &r : rx.ring) r.announced = true;
    CHECK(dpPlan(dp, arena, &rx));
    dpProgram(dp, io);
    dpTxSetup(dp, io, 0, 0, 0, 0);
  }
  ~Rig() { std::free(memory); }

  struct Lease { uint8_t *va; uint64_t bus; uint32_t cookie; };
  Lease take()
  {
    HttRing &r = rx.ring[kHttRefill];
    const uint32_t tail = *r.tail / r.entryWords;
    if (*r.tail == *r.head) { std::printf("the refill ring ran dry\n"); std::exit(1); }
    const uint8_t *e = r.va + tail * r.entryWords * 4;
    const Lease lease{nullptr, dpdetail::addrOf(e), dpdetail::cookieOf(e)};
    *r.tail = (tail + 1) % r.entries * r.entryWords;
    CHECK(page.count(lease.bus) && inFlight.insert(lease.bus).second);   // mapped, and not already the chip's
    return {page[lease.bus], lease.bus, lease.cookie};
  }

  Lease receive(const Msdu &m)
  {
    const Lease lease = take();
    uint8_t *va = lease.va;
    const bool first = m.place & kFirst;
    put(va + kRxDescInfo14, m.done ? kRxDescMsduDone : 0);
    put(va + kRxDescInfo13, m.info13);
    va[64] = uint8_t(m.info7);
    va[65] = uint8_t(m.info7 >> 8);
    const uint32_t info5 = (first ? kRxDescFirstMsdu : 0) | (m.place & kLast ? kRxDescLastMsdu : 0) | 2u << kRxDescL3PadShift;
    va[kRxDescInfo5] = uint8_t(info5);
    va[kRxDescInfo5 + 1] = uint8_t(info5 >> 8);
    put(va + kRxDescInfo10, uint32_t(m.frame.size()));
    put(va + kRxDescInfo11, m.decap << kRxDescDecapShift | m.info11);
    put(va + kRxDescMpduInfo4, kRxDescFrameCtrlValid | kRxDescAddr1Valid | kRxDescAddr2Valid | kRxDescSeqCtrlValid);
    put(va + 196, first && (m.amsdu || m.place != kLone) ? 1u << 30 : 0);
    put(va + kRxDescMpduInfo3, kRxDescAstValid);
    va[kRxDescPeerId] = first ? 11 : 77;
    va[kRxDescPeerId + 1] = 0;
    put(va + kRxDescFrameCtrl, 0x0208);
    std::memcpy(va + kRxDescAddr1, first ? m.ra : kOther, 6);
    std::memcpy(va + kRxDescAddr2, first ? kAp : kOther, 6);
    va[kRxDescSeqCtrl] = uint8_t(first ? m.seq : 0xee);
    va[kRxDescSeqCtrl + 1] = uint8_t(first ? m.seq >> 8 : 0xee);
    std::memcpy(va + kRxDescBytes + 2, m.frame.data(), m.frame.size());
    return lease;
  }

  uint8_t *entry(CeRing &r)
  {
    uint8_t *e = r.va + *r.theirs * 4;
    std::memset(e, 0, r.words * 4);
    *r.theirs = (*r.theirs / r.words + 1) % r.entries * r.words;
    return e;
  }
  Lease reo(const Msdu &m)
  {
    const Lease l = receive(m);
    uint8_t *e = entry(dp.reo);
    httdetail::putBuffer(e, l.bus, rx.rbm, l.cookie);
    put(e + 16, m.place | (m.continues ? kDpMsduContinuation : 0) | uint32_t(m.frame.size()) << kDpMsduLenShift);
    return l;
  }
  void release(const Msdu &m, uint32_t why = kDpRelSrcReo)
  {
    const Lease l = receive(m);
    uint8_t *e = entry(dp.rel3);
    httdetail::putBuffer(e, l.bus, rx.rbm, l.cookie);
    put(e + 8, why);
  }
  // One MPDU on the RXDMA error ring, its MSDUs in a link descriptor.
  void monitorOther(const std::vector<Msdu> &mpdu, uint32_t link)
  {
    uint8_t *l = dp.linkVa + link * kDpLinkDescBytes;
    std::memset(l, 0, kDpLinkDescBytes);
    for (size_t i = 0; i < mpdu.size(); ++i) {
      const Lease b = receive(mpdu[i]);
      uint8_t *info = l + kDpLinkMsduAt + i * kDpLinkMsduBytes;
      httdetail::putBuffer(info, b.bus, rx.rbm, b.cookie);
      put(info + 8, mpdu[i].place);
    }
    HttRing &r = rx.ring[kHttErrDst];
    const uint32_t slot = *r.head / r.entryWords;
    uint8_t *e = r.va + slot * r.entryWords * 4;
    std::memset(e, 0, r.entryWords * 4);
    httdetail::putBuffer(e, dp.linkBus + link * kDpLinkDescBytes, kDpRbmIdleDescDev0, link);
    put(e + 8, uint32_t(mpdu.size()));
    put(e + 24, 1);
    *r.head = (slot + 1) % r.entries * r.entryWords;
  }

  template <class Deliver>
  uint32_t poll(Deliver deliver)
  {
    inFlight.clear();   // the model completes every buffer it takes before the host looks
    httTurn(rx);
    return dpPoll(dp, io, deliver);
  }
};

// ---- the rules, one MPDU at a time; the lone frame after each must always arrive
static void testAmsduRules()
{
  Rig rig;
  auto run = [&](const char *name, std::vector<Msdu> mpdu, std::vector<unsigned> wanted, bool splitPolls) {
    std::vector<Bytes> got;
    auto deliver = [&](uint32_t, const uint8_t *f, uint32_t n) { got.emplace_back(f, f + n); };
    for (const Msdu &m : mpdu) {
      rig.reo(m);
      if (splitPolls) rig.poll(deliver);
    }
    const Msdu after{.frame = frameTo(kOwn, 60, 0xaf)};
    rig.reo(after);
    rig.poll(deliver);
    std::vector<Bytes> want;
    for (unsigned i : wanted) want.push_back(mpdu[i].frame);
    want.push_back(after.frame);
    if (got != want) {
      ++failures;
      std::printf("FAIL A-MSDU rule: %s (%s): %zu frames delivered, %zu expected\n", name, splitPolls ? "split" : "one poll",
                  got.size(), want.size());
    }
  };
  const Msdu a{.frame = frameTo(kOwn, 100, 1), .place = kFirst}, b{.frame = frameTo(kOwn, 1400, 2), .place = 0},
             c{.frame = frameTo(kOwn, 46, 3), .place = kLast};
  auto with = [](Msdu m, auto change) { change(m); return m; };
  auto to = [&](const Msdu &m, const uint8_t *da) { return with(m, [&](Msdu &x) { std::memcpy(x.frame.data(), da, 6); }); };
  auto eapol = [&](const Msdu &m, const uint8_t *da) {
    return with(to(m, da), [](Msdu &x) { x.frame[12] = 0x88; x.frame[13] = 0x8e; });
  };
  auto flags = [&](const Msdu &m, uint32_t info13) { return with(m, [&](Msdu &x) { x.info13 = info13; }); };
  for (bool split : {false, true}) {
    run("a sound one", {a, b, c}, {0, 1, 2}, split);
    run("one subframe", {with(a, [](Msdu &m) { m.place = kLone; m.amsdu = true; })}, {0}, split);
    // CVE-2020-24588: a plain MPDU read as an A-MSDU begins with its own LLC/SNAP header
    run("an LLC/SNAP DA", {to(a, kLlc), b, c}, {}, split);
    run("an LLC/SNAP DA, one subframe", {with(to(a, kLlc), [](Msdu &m) { m.place = kLone; m.amsdu = true; })}, {}, split);
    run("a lone MSDU to that address", {with(to(a, kLlc), [](Msdu &m) { m.place = kLone; })}, {0}, split);
    auto group = [&](Msdu m) { m.ra = kGroup; return to(m, kGroup); };
    run("sent to a group", {group(a), group(b), group(c)}, {}, split);
    run("a group DA inside a unicast one (DMS)", {to(a, kGroup), b, to(c, kGroup)}, {0, 1, 2}, split);
    run("another station's in the middle", {a, to(b, kOther), c}, {0, 2}, split);
    run("another station's first", {to(a, kOther), b, c}, {1, 2}, split);
    run("EAPOL to us and to the PAE group", {a, eapol(b, kOwn), eapol(c, kPae)}, {0, 1, 2}, split);
    run("EAPOL to another group", {a, eapol(b, kGroup), c}, {0, 2}, split);
    run("an errored first", {flags(a, 1u << 12), b, c}, {}, split);
    run("an errored later one", {a, flags(b, 1u << 29), c}, {0}, split);
    run("the chip could not take it apart", {with(a, [](Msdu &m) { m.info7 = 1u << 15; }), b, c}, {}, split);
    run("nor its later part", {a, with(b, [](Msdu &m) { m.info7 = 1u << 15; }), c}, {0}, split);
    run("the parser's general flag (ath12k drops nothing for it)", {flags(a, 1u << 15), b, c}, {0, 1, 2}, split);
    run("a first not done", {with(a, [](Msdu &m) { m.done = false; }), b, c}, {}, split);
    run("a first of another decapsulation", {with(a, [](Msdu &m) { m.decap = kRxDecapRaw; }), b, c}, {}, split);
    run("a first over two buffers", {with(a, [](Msdu &m) { m.continues = true; }), a, b, c}, {}, split);
    run("a later one over two buffers", {a, with(b, [](Msdu &m) { m.continues = true; }), b, c}, {0, 3}, split);
    run("its first subframe never came", {b, c}, {}, split);
    run("its last subframe never came", {a, b}, {0, 1}, split);
  }
  // an entry of the ring that cannot be read takes the rest of its MPDU with it
  for (unsigned bad = 0; bad < 2; ++bad) {
    std::vector<Bytes> got;
    auto deliver = [&](uint32_t, const uint8_t *f, uint32_t n) { got.emplace_back(f, f + n); };
    const uint32_t at = *rig.dp.reo.theirs;
    const auto lease = rig.reo(a);
    uint8_t *e = rig.dp.reo.va + at * 4;
    if (bad) put(e + 28, kDpReoBufTypeLinkDesc);
    else put(e, uint32_t(lease.bus) + 4096);
    rig.reo(b);
    rig.reo(c);
    rig.poll(deliver);
    CHECK(got.empty());
  }
  // the release ring has its own MPDU: one in progress on REO2SW1 goes on around it
  {
    std::vector<Bytes> got;
    auto deliver = [&](uint32_t, const uint8_t *f, uint32_t n) { got.emplace_back(f, f + n); };
    const Msdu arp{.frame = frameTo(kGroup, 46, 9, 0x0806), .info13 = kRxDescMcbc, .ra = kGroup};
    rig.reo(a);
    rig.poll(deliver);
    rig.release(arp);
    rig.release(to(a, kLlc));
    rig.release(c);
    rig.poll(deliver);
    rig.reo(c);
    rig.poll(deliver);
    CHECK((got == std::vector<Bytes>{a.frame, arp.frame, c.frame}));
  }
}

// ---- the RXDMA error ring's MPDUs (AWDL's monitor path up): en0's frames come back through the same rules, and the later
// subframes by their first one's addresses, never by what their own buffers hold
static void testMonitorOther()
{
  Rig rig;
  rig.rx.moOwned = true;
  DpRxDedup dedup;
  DpAwdlMoStats stats;
  const DpRxAssociation en0{kAp, kOwn, 11, true};
  uint32_t link = 0;
  uint64_t now = 1000000;
  auto run = [&](const std::vector<Msdu> &mpdu, std::vector<unsigned> wanted) {
    std::vector<Bytes> got, want;
    for (unsigned i : wanted) want.push_back(mpdu[i].frame);
    rig.monitorOther(mpdu, link++);
    dpPollAwdlMo(rig.dp, rig.io, stats, false, &en0, 5745, now, &dedup,
                 [](auto...) { return false; }, [](auto...) { return false; },
                 [&](uint32_t, const uint8_t *f, uint32_t n) { got.emplace_back(f, f + n); });
    rig.inFlight.clear();
    CHECK(got == want);
  };
  const Msdu a{.frame = frameTo(kOwn, 100, 1), .place = kFirst, .seq = 0x100},
             b{.frame = frameTo(kOwn, 1400, 2), .place = 0, .seq = 0x100},
             c{.frame = frameTo(kOwn, 46, 3), .place = kLast, .seq = 0x100};
  auto change = [](Msdu m, const uint8_t *da, uint16_t seq, const uint8_t *ra = kOwn) {
    std::memcpy(m.frame.data(), da, 6);
    m.seq = seq;
    m.ra = ra;
    return m;
  };
  run({a, b, c}, {0, 1, 2});
  run({a, b, c}, {});                                                                       // the same MPDU again
  run({change(a, kLlc, 0x110), b, c}, {});
  run({change(a, kOwn, 0x120, kOther), b, c}, {});                                           // sent to another station
  run({change(a, kOwn, 0x130), change(b, kOther, 0), c}, {0, 2});
  run({change(a, kOther, 0x140), b, c}, {1, 2});
  run({change(a, kOther, 0x140), b, c}, {});                                                 // its key was learned all the same
  run({Msdu{.frame = frameTo(kOwn, 80, 5), .seq = 0x150}}, {0});
  Msdu broken = change(a, kOwn, 0x160);
  broken.info7 = 1u << 15;
  run({broken, b, c}, {});
  CHECK(stats.errLinksReturned == link && stats.errRecycled == stats.errMsdus && !stats.errBadCookie);
}

// ---- a station transfer
struct Page {
  std::unique_ptr<uint8_t[]> data{new uint8_t[kRxBufferBytes]};
  enum { spare, posted, retired, stack, freed } state = spare;
};

static void testTransfer(bool loans)
{
  Rig rig;
  std::mt19937 random(loans ? 1227 : 57);
  Hash sent, received, sentGroup, receivedGroup;
  RxPacketPool pool;
  std::deque<Page> pages;
  uint64_t nextBus = 0x90000000ull;
  bool allocator = true;
  uint32_t lent = 0, copied = 0;
  std::deque<std::pair<Page *, std::pair<uint32_t, uint32_t>>> held;   // the stack's: page, offset and length
  std::map<void *, uint32_t> offsets;
  auto allocate = [&]() -> RxPacketPage {
    if (!allocator) return {};
    pages.emplace_back();
    Page &p = pages.back();
    nextBus += 4096;
    return {&p, p.data.get(), nextBus};
  };
  auto install = [&](uint32_t buffer, const RxPacketPage &p) {
    static_cast<Page *>(p.packet)->state = Page::posted;
    pool.bank[buffer] = !pool.bank[buffer];
    pool.posted[buffer] = p;
    rig.rx.refillVa[buffer] = p.data;
    rig.rx.refillBus[buffer] = p.pa;
    rig.page[p.pa] = p.data;
  };
  auto consume = [&](size_t keep) {
    while (held.size() > keep) {   // the stack reads the frame long after the slot was posted again
      auto [p, at] = held.front();
      held.pop_front();
      CHECK(p->state == Page::stack);
      received.add(p->data.get() + at.first, at.second);
      p->state = Page::freed;
      p->data.reset();
    }
  };
  auto flush = [&] {   // PianoWifi.cpp's rxFlushLoans
    httRefillFlush(rig.rx);
    pool.drainRetired([&](const RxPacketLoan &loan) {
      auto *p = static_cast<Page *>(loan.packet);
      CHECK(p->state == Page::retired);
      p->state = Page::stack;
      held.push_back({p, {offsets[p], loan.length}});
    });
    pool.refill(allocate);
  };
  if (loans) {
    // Replace the arena's buffers with pages before anything is taken: the ring is filled again with them.
    for (uint32_t i = 0; i < kRxRefillEntries - 1; ++i) {
      rig.page.erase(rig.rx.refillBus[i]);
      install(i, allocate());
    }
    pool.postedCount = kRxRefillEntries - 1;
    HttRing &r = rig.rx.ring[kHttRefill];
    *r.tail = r.ours * r.entryWords;
    for (uint32_t i = 0; i < kRxRefillEntries - 1; ++i) CHECK(httRefillPost(rig.rx, i));
    httRefillFlush(rig.rx);
    pool.refill(allocate);
  }
  auto deliver = [&](uint32_t, const uint8_t *frame, uint32_t length) {
    if (!(memcmp(frame, kGroup, 6))) {
      receivedGroup.add(frame, length);
      return;
    }
    const uint32_t buffer = rig.dp.rxDeliveryBuffer;
    if (loans) {
      if (pool.retiredCount == kRxLoanBatch) flush();
      uint64_t oldBus = rig.rx.refillBus[buffer];
      const bool staged = pool.replaceForLoan(buffer, length, 0, [&](const RxPacketPage &old) {
        CHECK(frame >= old.data && frame + length <= old.data + kRxBufferBytes);
        offsets[old.packet] = uint32_t(frame - old.data);
        static_cast<Page *>(old.packet)->state = Page::retired;
        return true;
      }, [&](const RxPacketPage &p) { install(buffer, p); }, [&](bool bank) {
        CHECK(bank != pool.bank[buffer]);
        rig.page.erase(oldBus);
      });
      if (staged) {
        ++lent;
        return;
      }
      flush();
      consume(0);   // what was lent before this copy comes first
    }
    ++copied;
    received.add(frame, length);
  };
  uint32_t polls = 0, splits = 0;
  uint16_t seq = 0;
  constexpr uint32_t kMpdus = 8000;
  for (uint32_t i = 0; i < kMpdus; ++i) {
    const uint32_t subframes = random() % 3 ? 2 + random() % 6 : 1;
    const uint32_t kind = random() % 64;   // 0..3: an MPDU of which nothing may arrive
    ++seq;
    for (uint32_t k = 0; k < subframes; ++k) {
      Msdu m;
      m.frame = frameTo(kOwn, 46 + random() % 1455, 0);
      const uint32_t seed = uint32_t(random());
      for (size_t at = 14; at < m.frame.size(); ++at) m.frame[at] = uint8_t(seed >> (at % 4 * 8)) ^ uint8_t(at * 7);
      m.place = (k ? 0 : kFirst) | (k + 1 == subframes ? kLast : 0);
      m.seq = seq;
      if (subframes > 1 && k == 0 && kind == 0) std::memcpy(m.frame.data(), kLlc, 6);
      if (subframes > 1 && k == 0 && kind == 1) m.info13 = 1u << 31;
      if (subframes == 1 || kind > 1) sent.add(m.frame.data(), uint32_t(m.frame.size()));
      rig.reo(m);
      if (random() % 97 == 0) {   // a group frame on the release ring, in the middle of whatever this ring carries
        const Msdu g{.frame = frameTo(kGroup, 46 + random() % 1000, uint8_t(i), 0x86dd), .info13 = kRxDescMcbc, .ra = kGroup};
        sentGroup.add(g.frame.data(), uint32_t(g.frame.size()));
        rig.release(g);
      }
      if (random() % 40 == 0) {
        splits += k + 1 != subframes;
        allocator = random() % 3 != 0;
        rig.poll(deliver);
        flush();
        consume(random() % 400);
        ++polls;
      }
    }
  }
  allocator = true;
  rig.poll(deliver);
  flush();
  consume(0);
  CHECK(sent == received && sentGroup == receivedGroup);
  CHECK(splits > 200 && rig.dp.st.rxBadCookie == 0 && !rig.dp.st.rxMulti);
  if (loans) {
    CHECK(lent > 1000 && copied > 500);
    uint32_t owned = 0;
    for (const Page &p : pages) owned += p.state != Page::freed;
    CHECK(owned == kRxRefillEntries - 1 + pool.spareCount);
    for (uint32_t i = 0; i < kRxRefillEntries - 1; ++i) CHECK(static_cast<Page *>(pool.posted[i].packet)->state == Page::posted);
    pool.releaseAfterFence([](void *owner) {
      auto *p = static_cast<Page *>(owner);
      CHECK(p->state != Page::freed);
      p->state = Page::freed;
    });
    for (const Page &p : pages) CHECK(p.state == Page::freed);
  }
  // no buffer lost: every one is in the refill ring or waits for room in it
  std::set<uint64_t> buses;
  httTurn(rig.rx);
  HttRing &r = rig.rx.ring[kHttRefill];
  for (uint32_t at = *r.tail / r.entryWords; at != *r.head / r.entryWords; at = (at + 1) % r.entries)
    buses.insert(dpdetail::addrOf(r.va + at * r.entryWords * 4));
  CHECK(buses.size() == kRxRefillEntries - 1);
  std::printf("  transfer by %s: %llu MSDUs, %llu bytes, hash %016llx, %u lent, %u copied, %u polls, %u A-MSDUs split\n",
              loans ? "loan" : "copy", (unsigned long long)received.frames, (unsigned long long)received.bytes,
              (unsigned long long)received.value, lent, copied, polls, splits);
}

// ---- the checksum engines
static void testChecksums()
{
  constexpr uint32_t v4 = 1u << 10, v6 = 1u << 11, tcp = 1u << 12, udp = 1u << 13, read = 1u << 19 | 1u << 21;
  struct Case { uint32_t info11, info13; bool good; };
  const Case cases[] = {
    {v4 | tcp | read, 0, true}, {v4 | udp | read, 0, true}, {v6 | tcp | read, 0, true}, {v6 | udp | read, 0, true},
    {v4 | tcp | read, 1u << 18, false}, {v4 | tcp | read, 1u << 19, false},   // a wrong checksum: the stack looks and counts
    {v4 | udp | read | 1u << 14, 0, false}, {v6 | udp | read | 1u << 20, 0, false},
    {v4 | tcp | 1u << 19, 0, false}, {v4 | tcp | 1u << 21, 0, false}, {v4 | read, 0, false}, {tcp | read, 0, false},
    {v4 | v6 | tcp | read, 0, false}, {v4 | tcp | udp | read, 0, false}, {0, 0, false},
  };
  Rig rig;
  size_t at = 0;
  auto deliver = [&](uint32_t, const uint8_t *, uint32_t) {
    CHECK(rig.dp.rxChecksumGood == cases[at++ % std::size(cases)].good);
  };
  for (const Case &c : cases) rig.reo({.frame = frameTo(kOwn, 60, 1), .info13 = c.info13, .info11 = c.info11});
  for (const Case &c : cases) rig.release({.frame = frameTo(kOwn, 60, 1), .info13 = c.info13, .info11 = c.info11});
  rig.poll(deliver);
  CHECK(at == 2 * std::size(cases) && !rig.dp.rxChecksumGood);
  // transmit: the five enables beside the length, on the packet's own descriptor only
  Dp &dp = rig.dp;
  dp.txFreePacket = [](void *) {};
  const uint8_t bytes[64] = {};
  auto stage = [&](bool checksum) {
    CHECK(dpStageTxPacket(dp, 64, false, true, &rig, [&](DpTxBuf &b, uint32_t) { return dpCopyTxBounce(dp.txCache, b, bytes, 64); },
                          checksum));
  };
  stage(true);
  stage(false);
  CHECK(dpStageTx(dp, bytes, 64));
  const uint32_t want[] = {0x001f0040, 0x40, 0x40};
  for (unsigned i = 0; i < 3; ++i) CHECK(dpdetail::get32(dp.tcl.va + i * dp.tcl.words * 4 + 16) == want[i]);
  dpReleaseTxAfterFence(dp);
}

// ---- transmit: who owns a packet, and when
static void testTransmit()
{
  struct Packet { Bytes bytes; unsigned freed = 0; };
  static Rig *rigNow;
  static std::set<uint32_t> mapped;
  static bool syncs;
  Rig rig;
  rigNow = &rig;
  mapped.clear();
  syncs = true;
  Dp &dp = rig.dp;
  dp.txFreePacket = [](void *p) { ++static_cast<Packet *>(p)->freed; };
  dp.txUnmap = [](uint32_t slot) { CHECK(mapped.erase(slot) == 1); rigNow->page.erase(0xa0000000ull + slot * 8192ull); };
  dp.txSync = [] { return syncs; };
  std::deque<Packet> packets;
  std::mt19937 random(8);
  Hash sent, aired;
  struct Air { uint64_t bus; uint32_t cookie; };
  std::vector<Air> air;
  uint32_t airTail = 0;
  auto submit = [&](bool direct) {
    if (!dpTxRoom(dp)) return false;
    packets.push_back({frameTo(kAp, 46 + random() % 1455, uint8_t(random()), 0x0800, kOwn)});
    Packet &p = packets.back();
    CHECK(dpStageTxPacket(dp, uint32_t(p.bytes.size()), false, true, &p, [&](DpTxBuf &b, uint32_t slot) -> uint64_t {
      if (!direct) return dpCopyTxBounce(dp.txCache, b, p.bytes.data(), uint32_t(p.bytes.size()));
      b.mapped = true;
      CHECK(mapped.insert(slot).second);   // a slot's translation is never made twice without its unmap
      rig.page[0xa0000000ull + slot * 8192ull] = p.bytes.data();
      return 0xa0000000ull + slot * 8192ull;
    }));
    sent.add(p.bytes.data(), uint32_t(p.bytes.size()));
    return true;
  };
  auto transmit = [&] {   // the chip reads each frame through its descriptor's address
    dpPublishTx(dp, rig.io);
    for (; airTail != rig.regs[dp.tcl.r2] / dp.tcl.words; airTail = (airTail + 1) % dp.tcl.entries) {
      const uint8_t *e = dp.tcl.va + airTail * dp.tcl.words * 4;
      const uint64_t bus = dpdetail::addrOf(e);
      const uint32_t cookie = dpdetail::cookieOf(e), slot = cookie & (kDpTxBuffers - 1);
      const uint8_t *data = bus == dp.tx[slot].bus ? dp.tx[slot].va : rig.page.count(bus) ? rig.page[bus] : nullptr;
      CHECK(data);
      if (data) aired.add(data, dpdetail::get32(e + 16) & 0xffff);
      air.push_back({bus, cookie});
    }
    *dp.tcl.theirs = airTail * dp.tcl.words;
  };
  auto complete = [&](const Air &a) {
    uint8_t *e = rig.entry(dp.txComp);
    httdetail::putBuffer(e, a.bus, kDpRbmSw0, a.cookie);
    put(e + 8, kDpRelSrcTqm);
  };
  auto poll = [&] { dpPoll(dp, rig.io, [](auto...) { CHECK(false); }); };
  uint32_t stale = 0;
  std::vector<Air> done;
  for (unsigned round = 0; round < 600; ++round) {
    for (unsigned i = random() % 64; i--;) submit(random() % 4 != 0);
    transmit();
    syncs = random() % 5 != 0;   // an invalidation that has not finished keeps the packets
    for (unsigned i = random() % 64; i-- && !air.empty();) {
      const size_t at = random() % air.size();   // out of order
      complete(air[at]);
      done.push_back(air[at]);
      air[at] = air.back();
      air.pop_back();
    }
    if (!done.empty() && random() % 4 == 0) {
      complete(done[random() % done.size()]);   // an old completion again, its slot perhaps another packet's by now
      ++stale;
    }
    poll();
  }
  syncs = true;
  poll();
  CHECK(aired == sent && dp.st.txBadCookie == stale && stale > 50);
  unsigned waiting = 0;
  for (const Packet &p : packets) { CHECK(p.freed <= 1); waiting += !p.freed; }
  CHECK(waiting == air.size());
  // a stop with frames on the air: they stay the chip's until it completes them or its DMA is fenced
  while (air.size() < 40) { submit(true); submit(false); transmit(); }
  dpTxStop(dp);
  CHECK(!submit(true));
  poll();
  const unsigned before = unsigned(air.size());
  for (unsigned i = 0; i < 10; ++i) { complete(air.back()); done.push_back(air.back()); air.pop_back(); }
  poll();
  waiting = 0;
  for (const Packet &p : packets) waiting += !p.freed;
  CHECK(waiting == before - 10);
  dpReleaseTxAfterFence(dp);
  dpReleaseTxAfterFence(dp);
  for (const Packet &p : packets) CHECK(p.freed == 1);
  CHECK(dp.txFreeCount == kDpTxBuffers);
  // the completions of before the fence, late, against the slots' next packets
  mapped.clear();
  dp.txReady = true;
  const size_t old = packets.size();
  const uint32_t bad = dp.st.txBadCookie;
  while (submit(true)) transmit();
  for (const Air &a : std::vector<Air>(air.begin(), air.begin() + 20)) complete(a);
  poll();
  CHECK(dp.st.txBadCookie == bad + 20);
  for (size_t i = old; i < packets.size(); ++i) CHECK(!packets[i].freed);
  dpReleaseTxAfterFence(dp);
  for (const Packet &p : packets) CHECK(p.freed == 1);
  std::printf("  transmit: %zu packets, %llu bytes, hash %016llx, %u stale completions refused\n", packets.size(),
              (unsigned long long)aired.bytes, (unsigned long long)aired.value, stale + 20);
}

int main()
{
  testAmsduRules();
  testMonitorOther();
  testChecksums();
  testTransfer(false);
  testTransfer(true);
  testTransmit();
  if (failures) {
    std::printf("datapath_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("datapath_host: all checks passed\n");
  return 0;
}
