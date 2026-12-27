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
  return passed == 20 && published && diag ? 0 : 1;
}
