// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// START cases adapted from drivers/soc/video/tests/enc_host.cpp (UPSTREAM-full-session-1227).
#include <cstdio>
#include <cstdlib>
#include "VideoBringup.h"
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %d %s\n", __LINE__, #x); std::exit(1); } } while (0)
#include "VideoEncodePeer.h"
using namespace encfixture;

static bool queuePublication()
{
  Peer p;
  const auto read = hfi::qhdr(hfi::kMsgq) + hfi::kQRead;
  uint32_t n = 0;
  bool produced = false, acquired = false, released = false;
  // Firmware posts between the empty check and publication of rx_req.
  auto barrier = [&] {
    if (!produced) {
      p.reply({Peer::packet(Start, 1, PortRaw, 0)}, 301);
      produced = true;
    } else if (n && !p.mem.ld(read)) acquired = true;
    else if (acquired && p.mem.ld(read)) released = true;
  };
  return !hfi::read(p.mem, hfi::kMsgq, p.rx, sizeof p.rx, &n, barrier) &&
         acquired && released && n == 64 && p.rx[1] == 301 && p.rx[9] == Start;
}

struct Delayed : Peer {
  uint32_t last = 0, flags = 0;
  bool missing = false, final = false, early = false;
  unsigned starts = 0;
  int send(unsigned bytes, const char *name) {
    const auto type = tx[9];
    if (type == Buffers && tx[16] == BufBitstream && !final) early = true;
    if (type != Start) return Peer::send(bytes, name);
    CHECK(tx[1] == activeSid && tx[10] == 3 && tx[12] == (starts ? PortBitstream : PortRaw));
    CHECK(!hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}));
    uint32_t used = 0;
    CHECK(!hfi::read(mem, hfi::kCmdq, rx, sizeof rx, &used, [] {}) && used == bytes);
    if (++starts == 2) {
      const auto first = last == PortRaw ? PortBitstream : PortRaw;
      reply({packet(Start, 4, last, 0)}, activeSid + 1);
      reply({packet(Start, 1, last, 0)}, activeSid + 1);
      reply({packet(Start, 1, PortNone, 0), packet(Start, 1, first, 0), packet(Start, 1, first, 0)});
      if (!missing) hw.armFire(hw.clock + 3000, [](void *arg) {
        auto &p = *static_cast<Delayed *>(arg);
        p.final = true;
        p.reply({packet(Start, p.flags, p.last, 0)});
      }, this);
    }
    return 0;
  }
};

static bool starts(bool stream, uint32_t last, int flags)
{
  Delayed p;
  p.last = last;
  p.missing = flags < 0;
  p.flags = p.missing ? 0 : uint32_t(flags);
  session::Layout layout;
  EncodeSelfTest<Delayed> t(p, layout);
  session::ResponseDispatcher<Delayed> routes;
  t.sessionId = 301;
  CHECK(routes.attach(0, t));
  p.streaming = t.streaming = stream;
  p.hw.attached = true;
  CHECK(t.g.configure(640, 480) && buildLayout(layout, t.g));
  p.bind(t.g, layout, nullptr, p.mem);
  const int rc = t.startSession();
  bool ok = p.starts == 2 && !p.early && routes.stale == 2;
  const auto line = layout.find(BufLine, 0);
  ok &= line && line->size == 700928 && line->port == PortBitstream && line->queued;
  CHECK(std::any_of(p.sent.begin(), p.sent.end(), [](const auto &s) { return s.type == PropStage && s.v0 == Stage2; }));
  if (flags == 1) ok &= !rc && p.final && t.r.ftb == 4 && p.bitstreamQueue.size() == 4;
  else ok &= rc == (p.missing ? kErrHfiTimeout : kErrHfi) && !t.r.ftb && p.bitstreamQueue.empty() &&
             t.r.errorType == Start && t.r.errorPort == last && t.r.errorFlags == p.flags;
  if (p.missing) ok &= p.hw.clock >= 2000000 && p.hw.clock < 2004000;
  if (!ok) std::printf("FAIL streaming=%d last=%u flags=%d rc=%d starts=%u early=%d ftb=%u\n",
                       stream, last, flags, rc, p.starts, p.early, t.r.ftb);
  CHECK(!t.shutdown() && t.r.closed);
  routes.detach(t);
  return ok;
}

// Both sessions publish onto the same MSGQ with identical timestamps and slot
// numbers. Only the SID selects the arena and the owner of each completion.
static bool pair(unsigned first)
{
  Delayed peer[2];
  session::Layout layout[2];
  EncodeSelfTest<Delayed> a(peer[0], layout[0]), b(peer[1], layout[1]);
  EncodeSelfTest<Delayed> *tx[] = {&a, &b};
  session::ResponseDispatcher<Delayed> routes;
  for (unsigned i = 0; i < 2; ++i) {
    auto &t = *tx[i];
    auto &p = peer[i];
    t.sessionId = 301 + 4*i;
    p.streaming = t.streaming = p.hw.attached = true;
    p.flags = 1;
    p.last = i ? PortRaw : PortBitstream;
    p.mem = peer[0].mem;
    p.joinedIdr = {0, 0, 1, 0x65, uint8_t(10+i)};
    p.inter = {0, 0, 1, 0x61, uint8_t(20+i)};
    CHECK(routes.attach(i, t) && t.g.configure(640, 480) && buildLayout(layout[i], t.g));
    CHECK(layout[i].place(session::kArenaBase + i * layout[0].arenaBytes()));
    p.bind(t.g, layout[i]);
    if (t.startSession() || p.early || !p.final) {
      CHECK(!t.shutdown());
      return false;
    }
  }
  std::vector<uint8_t> raw(a.g.rawBytes);
  auto send = [&](unsigned i, unsigned n) {
    pattern(a.g, n, [&](uint32_t pos, uint8_t value) { raw[pos] = value; });
    CHECK(!tx[i]->submitStream(raw.data(), raw.size(), frameNs(n, 30)));
  };
  auto take = [&](unsigned i, unsigned n) {
    uint8_t out[5];
    uint32_t size = 0;
    uint64_t timestamp = UINT64_MAX;
    CHECK(!tx[i]->takeStream(out, sizeof out, size, timestamp));
    CHECK(size == 5 && out[4] == 10*(n+1)+i && timestamp == frameNs(n, 30));
    CHECK(tx[i]->r.ebd == n+1 && tx[i]->r.fbd == n+1 && peer[i].patternOk == n+1);
  };
  const unsigned other = 1-first;
  send(other, 0);
  send(first, 0);
  CHECK(!tx[first]->pump() && tx[other]->r.ebd == 1);
  take(first, 0);
  CHECK(!tx[first]->shutdown() && tx[first]->r.closed);
  routes.detach(*tx[first]);
  take(other, 0);
  const auto stale = routes.stale;
  peer[other].reply({Peer::packet(Start, 4, PortRaw, 0)}, tx[first]->sessionId);
  send(other, 1);
  CHECK(!tx[other]->pump() && routes.stale == stale+1);
  take(other, 1);
  CHECK(!tx[other]->shutdown() && tx[other]->r.closed);
  routes.detach(*tx[other]);
  return true;
}

static bool diagnostics()
{
  Peer p;
  session::Layout layout;
  EncodeSelfTest<Peer> t(p, layout);
  t.openSent = true;
  auto enqueue = [](Peer &peer, const std::string &msg) {
    std::vector<uint32_t> words((17 + msg.size() + 4) / 4);
    words[0] = words.size() * 4;
    words[1] = 8;
    std::memcpy(reinterpret_cast<char *>(words.data()) + 17, msg.c_str(), msg.size());
    CHECK(!hfi::write(peer.mem, hfi::kDbgq, words.data(), words[0], [] {}));
  };
  for (unsigned i = 0; i < 24; ++i) enqueue(p, "backlog");
  enqueue(p, std::string(800, 'x') + "rejection detail");
  struct Context { Peer &peer; decltype(enqueue) &write; } ctx{p, enqueue};
  p.hw.armFire(1000, [](void *arg) {
    auto &c = *static_cast<Context *>(arg);
    c.write(c.peer, "late diagnostic");
  }, &ctx);
  t.fail(kErrHfi, Start, 4, PortRaw);
  return p.hw.log.find("rejection detail") != std::string::npos &&
         p.hw.log.find("late diagnostic") != std::string::npos;
}

int main()
{
  unsigned passed = 0;
  for (bool stream : {false, true})
    for (uint32_t last : {PortRaw, PortBitstream})
      for (int flags : {1, 0, 4, 5, -1}) passed += starts(stream, last, flags);
  std::printf("START %u/20\n", passed);
  const bool published = queuePublication();
  std::printf("MSGQ publication %s\n", published ? "PASS" : "FAIL");
  const bool diag = diagnostics();
  std::printf("Q2 late rejection %s\n", diag ? "PASS" : "FAIL");
  const unsigned pairs = pair(0) + pair(1);
  std::printf("Shared MSGQ pairs %u/2\n", pairs);
  return passed == 20 && published && diag && pairs == 2 ? 0 : 1;
}
