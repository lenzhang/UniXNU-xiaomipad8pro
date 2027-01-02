// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline stock H4 endpoint. Only invented handles and payloads.
// linkReady's packets and expectations are adapted from yzddmr6/onepluspad-2pro-macos
// 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/bluetooth/tests/{hci_shim.cpp,h4_att_mtu_replay.cpp}.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../include stock_h4_host.cpp -o /tmp/stock_h4_host && /tmp/stock_h4_host
#include <cstdio>
#include "StockH4.h"
#include "BtAudioWatch.h"
#include "BtLinkWatch.h"
#include "BtTtySession.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace pianobt;
using Bytes = std::vector<uint8_t>;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

static Bytes command(uint16_t op, const Bytes &args = {})
{
  Bytes b(args.size() + 4);
  CHECK(args.size() < 256 && h4Command(b.data(), b.size(), op, args.data(), uint8_t(args.size())) == b.size());
  return b;
}

static Bytes answer(uint16_t op, uint8_t result = 0, uint8_t credit = 1, Bytes extra = {})
{
  Bytes b{4, 14, uint8_t(4 + extra.size()), credit, uint8_t(op), uint8_t(op >> 8), result};
  b.insert(b.end(), extra.begin(), extra.end());
  return b;
}

struct Port {
  StockH4 endpoint;
  H4LeScanClamp coex;
  H4SyncEnhancer voice;
  Bytes queue, host;
  size_t cursor = 0, space = 999999;
  Port() { reset(); }
  void reset()
  {
    endpoint.reset();
    const uint8_t random[] = {1,2,3,4,5,0xc6};
    endpoint.seed(random);
    voice.reset();
    coex.reset();
    cursor = 0;
    queue.clear();
    host.clear();
  }
  Bytes send(const Bytes &append = {}, bool ch6 = false)
  {
    queue.insert(queue.end(), append.begin(), append.end());
    uint8_t frame[512], enhanced[H4SyncEnhancer::outCap(sizeof frame)], wire[H4LeScanClamp::outCap(sizeof enhanced)];
    const auto take = [&](uint8_t *dst, uint32_t max) {
      const auto count = std::min<size_t>(max, queue.size() - cursor);
      if (count) std::memcpy(dst, queue.data() + cursor, count);
      cursor += count;
      return uint32_t(count);
    };
    const auto n = coex.hostTxReady() ? endpoint.next(frame, sizeof frame, coex, take) : 0;
    const auto m = voice.host(frame, n, enhanced, sizeof enhanced, true, true, [](auto) {}, endpoint.wideVoice());
    const auto len = coex.host(enhanced, m, wire, sizeof wire, ch6, [](auto) {});
    return Bytes(wire, wire + len);
  }
  size_t offer(const uint8_t *p, size_t n)
  {
    return endpoint.receive(p, n, [&](const uint8_t *buf, size_t bytes) {
      const auto count = std::min(space, bytes);
      host.insert(host.end(), buf, buf + count);
      space -= count;
      return count;
    });
  }
  void reply(Bytes b = {})
  {
    voice.controller(b.data(), 0, b.size());
    uint8_t data[300];
    auto f = coex.filterController(b.data(), b.size(), data, sizeof data);
    CHECK(f.in == b.size() && offer(data, f.out) == f.out);
  }
};

static void toggles()
{
  const auto params = command(0x2041, {0,0,1,1,96,0,24,0});
  const auto scan = command(0xfe29, {0x43,2,1,0,1,0,0,0,0});
  const auto on = command(0x2042, {1,1,0,0,0,0});
  Port p;
  for (size_t split = 0; split <= scan.size(); ++split) {
    p.reset();
    CHECK(p.send(params) == params);
    p.reply(answer(0x2041));
    CHECK(p.host == answer(0x2041));
    p.host.clear();
    Bytes first = p.send(Bytes(scan.begin(), scan.begin() + split));
    if (split < scan.size()) {
      CHECK(first.empty());
      first = p.send(Bytes(scan.begin() + split, scan.end()));
    }
    CHECK(first == on);
    CHECK(p.send(command(0x1001)).empty());
    p.reply(answer(0x2042, 0x0c, 2));
    CHECK(p.host == answer(0xfe29, 0x0c, 2));
    CHECK(p.send() == command(0x1001));
  }
  p.reset();
  CHECK(p.send(on) == on);
  p.reply(answer(0x2042));
  p.host.clear();
  const auto atomic = command(0xfdd0, {4,1,1,1,1,0,0,96,0,24,0,77});
  CHECK(p.send(atomic) == command(0x2042, Bytes(6)));
  p.reply(answer(0x2042, 0x12));
  CHECK(p.host == answer(0xfdd0, 0x12, 1, {4,1}) && p.send().empty() && p.coex.scanning());
  p.host.clear();
  CHECK(p.send(command(0xfdd0, {4,1,0,0,0,0,0,0,0,0,0})) == command(0x2042, Bytes(6)));
  p.reply(answer(0x2042, 0x0c));
  CHECK(p.host == answer(0xfdd0, 0x0c, 1, {4,1}) && p.send().empty() && p.coex.scanning());
  p.host.clear();
  CHECK(p.send(atomic) == command(0x2042, Bytes(6)));
  p.reply(answer(0x2042, 0, 0));
  CHECK(p.host.empty() && p.send().empty());
  p.reply(answer(0, 0, 1));
  CHECK(p.host == answer(0));
  p.host.clear();
  CHECK(p.send({}, true) == command(0x2041, {0,0,1,1,96,0,16,0}));
  p.reply(answer(0x2041));
  CHECK(p.host.empty() && p.send() == on);
  p.reply(answer(0x2042));
  CHECK(p.host == answer(0xfdd0, 0, 1, {4,1}));
  p.reset();
  Bytes multi(27);
  multi[0] = 4; multi[1] = 0x39;
  multi[3] = multi[9] = multi[18] = multi[20] = 1;
  multi[13] = 2;   // priority
  multi[21] = 96; multi[23] = 24;
  CHECK(p.send(command(0xfdd0, multi)) == params);
  p.reply(answer(0x2041));
  CHECK(p.send() == on);
  p.reply(answer(0x2042));
  CHECK(p.host == answer(0xfdd0, 0, 1, {4,0x39}));
  p.reset();
  CHECK(p.send(command(0xfdd0, multi)) == params);
  p.reply({4,15,4,12,1,0x41,0x20});
  CHECK(p.host == answer(0xfdd0, 0x0c, 1, {4,0x39}) && p.send().empty());
}

static void replies()
{
  Port p;
  // An unknown vendor command: the error with the first two parameters, without which the daemon waits for its time-out.
  for (auto op : {0xffff,0xfc18,0xfdd0,0xfe01}) {
    for (Bytes args : {Bytes{}, Bytes{1}, Bytes{1,22,9}}) {
      p.reset();
      CHECK(p.send(command(op, args)).empty());
      args.resize(2);
      for (unsigned i = 0; i < 9; ++i) {
        p.space = 1;
        p.reply();
      }
      CHECK(p.host == answer(op, 1, 1, args) && !p.endpoint.outputPending());
    }
  }
  // What the daemon and BlueTool ask of the controller of a Mac before they start it.
  const struct { uint16_t op; Bytes args, extra; } known[] = {
    {0xfc79, {}, {0x92,1,0,1,1,0}}, {0xfc5a, {}, {0x92,1,0,0,0,0,0,0}}, {0xfdd0, {1,0x17}, {1,0x17,0x92,0x79,1}},
    {0xfc01, {1,2,3,4,5,6}, {}}, {0xfc1a, {}, {}}, {0xfc1c, {1,2,0,1,1}, {}}, {0xfc1e, {0,0,0,0,0}, {}}, {0xfc7e, {1}, {}},
    {0x0c5a, {}, {0}}, {0x0c5b, {0}, {}},
  };
  for (const auto &k : known) {
    p.reset();
    p.space = 999;
    CHECK(p.send(command(k.op, k.args)).empty());
    p.reply();
    CHECK(p.host == answer(k.op, 0, 1, k.extra) && !p.endpoint.ownsTx());
  }
  // Also while a standard command is still out: no credit is invented.
  p.reset();
  CHECK(p.send(command(0x1001)) == command(0x1001));
  CHECK(p.send(command(0xfc79)).empty());
  p.reply();
  CHECK(p.host == answer(0xfc79, 0, 0, known[0].extra));
  CHECK(p.send(command(0x1009)).empty());
  p.host.clear();
  p.reply(answer(0x1001));
  CHECK(p.host == answer(0x1001) && p.send() == command(0x1009));
  // The daemon's start looks for both commands for erroneous data reporting (byte 18, bits 2 and 3).
  p.reset();
  Bytes supported(64), both(64);
  both[18] = 0x0c;
  p.reply(answer(0x1002, 0, 1, supported));
  CHECK(p.host == answer(0x1002, 0, 1, both));
  p.reset();
  p.space = 100;
  p.reply({2,3,0,4,0,8});
  CHECK(p.send(command(0xff00, {5,7})).empty());
  p.reply({4,3,1});
  CHECK(p.host == Bytes({2,3,0,4,0,8,4,3,1,4,14,6,1,0,255,1,5,7}));
  for (uint16_t op : {0x2003,0x1002,0x1001,0x0c14,0x2035}) {
    for (uint8_t status : {0,1}) {
      auto input = answer(op, status, 1, Bytes(65, 255)), want = input;
      if (op == 0x2003 && !status) want[11] = 0xdf;
      for (unsigned cut = 0; cut <= input.size(); ++cut) {
        p.reset();
        p.space = 0;
        CHECK(p.send(command(op)) == command(op));
        CHECK(p.offer(input.data(), cut) == cut);
        CHECK(p.offer(input.data() + cut, input.size() - cut) == input.size() - cut);
        CHECK(p.host.empty());
        for (unsigned i = 0; i < input.size(); ++i) {
          p.space = 1;
          p.offer(nullptr, 0);
        }
        CHECK(p.host == want);
      }
    }
  }
}

static void eventMask()
{
  Port p;
  const auto mask = [](uint8_t b0, uint8_t b1, uint8_t b5, uint8_t b7 = 0) { return command(0x2001, {b0,b1,0,0,0,b5,0,b7}); };
  const auto counts = [&](uint64_t seen, uint64_t changed, uint64_t from, uint64_t to) {
    const auto &c = p.endpoint.stats();
    return c.masks == seen && c.masksPatched == changed && c.maskFrom == from && c.maskTo == to;
  };
  CHECK(counts(0, 0, 0, 0));
  // Nothing known of the controller yet: the two link-ready events, and not the connection event it may not have.
  CHECK(p.send(mask(31,0,1,0x80)) == mask(0x5f,8,0,0x80));
  CHECK(counts(1, 1, 0x800001000000001f, 0x800000000000085f));
  p.reply(answer(0x2001));
  p.reply(answer(0x2003, 0, 1, {0x3f,0x11,0,0,0,0x65,0,0}));
  uint64_t seen = 1;
  // The controller resets, the host's file does not close and the host does not ask again: what the controller can do stays known,
  // and so do the counters.
  for (unsigned i = 0; i < 3; ++i) {
    CHECK(p.send(mask(31,0,1)) == mask(0x5f,0x18,0));
    p.reply(answer(0x2001));
    CHECK(p.send(mask(29,0,1)) == mask(0x5d,8,0));   // no advertising reports wanted
    p.reply(answer(0x2001));
    CHECK(p.send(mask(2,0x10,0)) == mask(2,0x10,0));   // no connections wanted: as the host sent it
    p.reply(answer(0x2001));
    seen += 3;
    CHECK(counts(seen, 1 + 2 * (i + 1), 0x1002, 0x1002));
    if (i) p.reset();
    else p.reply(answer(0x0c03));
  }
  CHECK(p.send(command(0x2001, {0x7b,0x1a,6,0,0,0,0,0})) == command(0x2001, {0x7f,0x1a,6,0,0,0,0,0}));
  p.reply(answer(0x2001));
  // Only what the controller has: data length changes (feature 5), PHY updates (8 or 11), PAwR (43 or 44).
  const struct { Bytes features; uint8_t b0, b1, b5; } known[] = {
    {{0,0,0,0,0,0x08,0,0}, 31, 0, 1}, {{0,0,0,0,0,0x10,0,0}, 31, 0, 1}, {{0x20,0,0,0,0,0,0,0}, 0x5f, 0, 0},
    {{0,1,0,0,0,0,0,0}, 31, 8, 0}, {{0,8,0,0,0,0,0,0}, 31, 8, 0}, {{0,2,0,0,0,0,0,0}, 31, 0, 0},
  };
  for (const auto &k : known) {
    p.reply(answer(0x2003, 0, 1, k.features));
    CHECK(p.send(mask(31,0,1)) == mask(k.b0,k.b1,k.b5));
    p.reply(answer(0x2001));
  }
  // The mask split anywhere, between frames that only look like it. Nothing else changes.
  const auto before = p.endpoint.stats().masks;
  p.reply(answer(0x2003, 0, 1, {0x3f,0x11,0,0,0,0x65,0,0}));
  const auto real = mask(31,0x10,0);
  Bytes data{kH4Acl,9,0,12,0};
  data.insert(data.end(), real.begin(), real.end());
  const Bytes same[] = {command(0x0c01, Bytes(8, 31)), command(0x2001, Bytes(7, 31)), command(0x2001, Bytes(9, 31)), data};
  for (size_t cut = 0; cut <= real.size(); ++cut) {
    for (const Bytes &frame : same) {
      CHECK(p.send(frame) == frame);
      if (frame[0] == kH4Command) p.reply(answer(le16(&frame[1])));
    }
    Bytes wire = p.send(Bytes(real.begin(), real.begin() + cut));
    if (cut < real.size()) {
      CHECK(wire.empty());
      wire = p.send(Bytes(real.begin() + cut, real.end()));
    }
    CHECK(wire == mask(0x5f,0x18,0));
    p.reply(answer(0x2001));
  }
  CHECK(p.endpoint.stats().masks == before + real.size() + 1);
}

static Bytes connection(uint8_t h, uint8_t sub = 1)
{
  Bytes b{4,0x3e,uint8_t(sub == 1 ? 19 : 31),sub,0,h,0,0,0,1,2,3,4,5,6};
  b.resize(3 + b[2]);
  return b;
}
static Bytes remote(uint8_t h, uint8_t f0, uint8_t f1, uint8_t status = 0) { return {4,0x3e,12,4,status,h,0,f0,f1,0,0,0,0,0,0}; }
static Bytes gone(uint8_t h) { return {4,5,4,0,h,0,0x13}; }
static Bytes length(uint8_t h) { return {4,0x3e,11,7,h,0,0x1b,0,0x48,1,0x1b,0,0x48,1}; }
static Bytes phy(uint8_t h) { return {4,0x3e,6,0x0c,0,h,0,1,1}; }
static Bytes join(std::initializer_list<Bytes> parts)
{
  Bytes b;
  for (const auto &x : parts) b.insert(b.end(), x.begin(), x.end());
  return b;
}

// A passive peer: it can do both procedures and starts neither.
static void linkReady()
{
  Port p;
  const auto synth = [&] { return p.endpoint.stats().readySynth; };
  const auto from = [&](const Bytes &b) { p.host.clear(); p.reply(b); return p.host; };
  const Bytes mtu{2,0x40,0x20,7,0,3,0,4,0,2,0x17,0};   // the peer's first data, right behind its features
  p.reply(answer(0x2003, 0, 1, {0x3f,1,0,0,0,0x65,0,0}));

  // Behind the features and before the data, at once, however the stream and the reader's space are split.
  const Bytes wire = join({connection(0x40), remote(0x40, 0x20, 1), mtu}),
              want = join({connection(0x40), remote(0x40, 0x20, 1), length(0x40), phy(0x40), mtu});
  for (size_t cut = 0; cut <= wire.size(); ++cut) {
    for (size_t space : {size_t(1), size_t(17), size_t(999)}) {
      const auto n = synth();
      p.space = 999999;
      p.reply(gone(0x40));
      p.host.clear();
      Bytes left(wire.begin(), wire.begin() + cut);
      for (bool second : {false, true}) {
        if (second) left.insert(left.end(), wire.begin() + cut, wire.end());
        do {
          p.space = space;
          left.erase(left.begin(), left.begin() + p.offer(left.data(), left.size()));
        } while (!left.empty() || p.endpoint.outputPending());
      }
      CHECK(p.host == want && synth() == n + 2 && p.endpoint.leLinks() == 1);
    }
  }
  p.space = 999999;
  const auto n = synth();
  CHECK(from(remote(0x40, 0x20, 1)) == remote(0x40, 0x20, 1) && synth() == n);   // once for a link

  // What the controller did report is not reported again, before or after; another link's state is its own.
  CHECK(p.endpoint.leLinks() == 1);
  p.reply(connection(0x41, 0x0a));
  p.reply({4,0x3e,11,7,0x41,0,0xfb,0,0x48,8,0xfb,0,0x48,8});
  CHECK(from(remote(0x41, 0x20, 1)) == join({remote(0x41, 0x20, 1), phy(0x41)}) && synth() == n + 1);
  p.reply(connection(0x42, 0x29));
  p.reply({4,0x3e,6,0x0c,0,0x42,0,2,2});
  CHECK(from(remote(0x42, 0x20, 1)) == join({remote(0x42, 0x20, 1), length(0x42)}) && synth() == n + 2);
  CHECK(p.endpoint.leLinks() == 3);
  const Bytes late{4,0x3e,11,7,0x42,0,0xfb,0,0x48,8,0xfb,0,0x48,8};
  CHECK(from(late) == late && synth() == n + 2);

  // The peer cannot, its features could not be read, or there is no such link: nothing.
  p.reply(connection(0x43));
  for (const Bytes &quiet : {remote(0x43, 1, 0), remote(0x43, 0x20, 1, 0x1a), remote(0x99, 0x20, 1)})
    CHECK(from(quiet) == quiet && synth() == n + 2);
  // Nor when the controller cannot.
  p.reply(answer(0x2003, 0, 1, {0x1f,0,0,0,0,0,0,0}));
  CHECK(from(remote(0x43, 0x20, 1)) == remote(0x43, 0x20, 1) && synth() == n + 2);
  p.reply(answer(0x2003, 0, 1, {0x3f,1,0,0,0,0x65,0,0}));

  // A new link on a used handle starts over. A reset forgets the links and keeps the counters.
  p.reply(gone(0x41));
  CHECK(p.endpoint.leLinks() == 3);
  p.reply(gone(0x41));
  CHECK(p.endpoint.leLinks() == 3);
  p.reply(connection(0x41));
  CHECK(from(remote(0x41, 0x20, 1)) == join({remote(0x41, 0x20, 1), length(0x41), phy(0x41)}) && synth() == n + 4);
  p.reply({4,0x2c,17,0,0x41,0,1,2,3,4,5,6,2,1,0,60,0,60,0,0});
  CHECK(p.endpoint.leLinks() == 3);
  p.reply(answer(0x0c03));
  CHECK(!p.endpoint.leLinks() && synth() == n + 4);
  CHECK(from(remote(0x42, 0x20, 1)) == remote(0x42, 0x20, 1) && synth() == n + 4);
  p.reply(connection(0x42));
  p.reset();
  CHECK(!p.endpoint.leLinks() && synth() == n + 4);
}

// The other counters: LE data with the wrong start flag, vendor commands, an advertising set's address sent again.
static void counters()
{
  Port p;
  const auto &c = p.endpoint.stats();
  p.reply(connection(7));
  CHECK(p.send({2,7,0x20,1,0,8}) == Bytes({2,7,0,1,0,8}) && c.pbFixed == 1);
  CHECK(p.send({2,7,0x10,1,0,8}) == Bytes({2,7,0x10,1,0,8}) && p.send({2,8,0x20,1,0,8}) == Bytes({2,8,0x20,1,0,8}) && c.pbFixed == 1);
  CHECK(p.send(command(0xfc79)).empty());
  p.reply();
  CHECK(p.send(command(0xfdd0, {4,1,0,0,0,0,0,0,0,0,0})) == command(0x2042, Bytes(6)));
  p.reply(answer(0x2042));
  CHECK(p.send(command(0x1001)) == command(0x1001));
  p.reply(answer(0x1001));
  CHECK(c.vendor == 2 && !c.addressReplays && !c.masks && !c.readySynth);
  Bytes params(25);
  params[0] = 3;
  params[10] = 1;
  const auto early = command(0x2035, {3,9,8,7,6,5,0xc4});
  CHECK(p.send(early) == early);
  p.reply(answer(0x2035, 0x42));
  CHECK(p.send(command(0x2036, params)) == command(0x2036, params));
  p.reply(answer(0x2036, 0, 1, {7}));
  CHECK(p.send() == early && c.addressReplays == 1);
  p.reply(answer(0x2035));
  p.reset();
  CHECK(c.pbFixed == 1 && c.vendor == 2 && c.addressReplays == 1);
}

// The host uses a random address it has not set, or sets one for an advertising set it has not created.
static void addresses()
{
  const auto first = command(0x2005, {1,2,3,4,5,6});
  const Bytes own{9,8,7,6,5,0xc4};
  const auto hosts = command(0x2005, own);
  Bytes legacy(7), advertise(15), connect(25), scan{1,0,1,1,96,0,24,0}, extended(26);
  legacy[5] = advertise[5] = connect[12] = extended[1] = 1;
  const Bytes users[] = {command(0x200b, legacy), command(0x2006, advertise), command(0x200d, connect), command(0x2041, scan),
                         command(0x2043, extended)};
  for (const Bytes &user : users) {
    const uint16_t op = le16(&user[1]);
    Port p;
    CHECK(p.send(user) == first);
    CHECK(p.send(command(0x1001)).empty());
    p.reply(answer(0x2005));
    CHECK(p.host.empty() && p.endpoint.wireWork(p.coex) && p.send() == user);   // the host never sees the answer
    p.reply(answer(op));
    CHECK(p.host == answer(op) && p.send() == command(0x1001));
    p.reply(answer(0x1001));
    CHECK(p.send(user) == user);
    p.reply(answer(op));
    // Once the host has an address of its own, that one is used, also after a sleep, over which the host does not set it again.
    CHECK(p.send(hosts) == hosts);
    p.host.clear();
    p.reply(answer(0x2005));
    CHECK(p.host == answer(0x2005) && p.send(user) == user);
    p.reply(answer(op));
    p.reset();
    CHECK(p.send(user) == hosts);
    p.reply(answer(0x2005));
    CHECK(p.send() == user);
    p.reply(answer(op));
    // A reset by the host forgets it.
    CHECK(p.send(command(0x0c03)) == command(0x0c03));
    p.reply(answer(0x0c03));
    CHECK(p.send(user) == first);
    // Refused: the command goes out as it is, and the host gets the real error.
    p.host.clear();
    p.reply(answer(0x2005, 0x0c));
    CHECK(p.send() == user);
    p.reply(answer(op, 0x12));
    CHECK(p.host == answer(op, 0x12));
    // A public address needs none.
    Bytes open = user;
    open[4 + (op == 0x200d ? 12 : op == 0x2041 ? 0 : op == 0x2043 ? 1 : 5)] = 0;
    CHECK(p.send(open) == open);
  }
  // Apple's scan command names the address type too; the scan is stopped first.
  Port p;
  const auto on = command(0x2042, {1,1,0,0,0,0});
  CHECK(p.send(on) == on);
  p.reply(answer(0x2042));
  p.host.clear();
  CHECK(p.send(command(0xfdd0, {4,1,1,1,1,1,0,96,0,24,0})) == command(0x2042, Bytes(6)));
  p.reply(answer(0x2042));
  CHECK(p.send() == first);
  p.reply(answer(0x2005));
  CHECK(p.send() == command(0x2041, scan));
  p.reply(answer(0x2041));
  CHECK(p.send() == on && p.host.empty());
  p.reply(answer(0x2042));
  CHECK(p.host == answer(0xfdd0, 0, 1, {4,1}));
  // The daemon's zeros for interval, window and the duplicate filter.
  p.endpoint = {};
  p.reset();
  CHECK(p.send(command(0xfdd0, {4,1,1,7,1,0,0,0,0,0,0})) == command(0x2041, {0,0,1,1,16,0,16,0}));
  p.reply(answer(0x2041));
  CHECK(p.send() == on);
  p.reply(answer(0x2042));

  for (uint16_t op : {0x2036, 0x207f}) {
    p.reset();
    p.host.clear();
    const Bytes set{3,9,8,7,6,5,0xc4};
    const auto early = command(0x2035, set);
    Bytes params(op == 0x2036 ? 25 : 27);
    params[0] = 3;
    params[10] = 1;
    const auto create = command(op, params);
    CHECK(p.send(early) == early);
    CHECK(p.send(create).empty());
    p.reply(answer(0x2035, 0x42));
    CHECK(p.host == answer(0x2035));
    p.host.clear();
    CHECK(p.send() == create && p.send(command(0x1001)).empty());
    p.reply(answer(op, 0, 1, {7}));
    CHECK(p.host.empty() && p.send() == early);
    p.reply(answer(0x2035, op == 0x2036 ? 0 : 0x12, 2));
    CHECK(p.host == answer(op, op == 0x2036 ? 0 : 0x12, 2, {7}));
    CHECK(p.send() == command(0x1001));
    p.reply(answer(0x1001));
    p.host.clear();
    if (op == 0x2036) {   // the set has its address: nothing is added any more
      CHECK(p.send(create) == create);
      p.reply(answer(op, 0, 1, {7}));
      CHECK(p.host == answer(op, 0, 1, {7}) && p.send().empty());
    }
    // Any other refusal is the host's, and so is the failure to create the set.
    p.host.clear();
    CHECK(p.send(early) == early);
    p.reply(answer(0x2035, 0x0c));
    CHECK(p.host == answer(0x2035, 0x0c));
    p.host.clear();
    CHECK(p.send(early) == early);
    p.reply(answer(0x2035, 0x42));
    p.host.clear();
    CHECK(p.send(create) == create);
    p.reply(answer(op, 0x12, 1, {0}));
    CHECK(p.host == answer(op, 0x12, 1, {0}) && p.send().empty());
    // Removed sets take what was kept with them.
    CHECK(p.send(command(0x203d)) == command(0x203d));
    p.reply(answer(0x203d));
    CHECK(p.send(create) == create);
    p.host.clear();
    p.reply(answer(op, 0, 1, {7}));
    CHECK(p.host == answer(op, 0, 1, {7}) && p.send().empty());
  }
}

static void largePackets()
{
  for (auto kind : {kH4Acl, kH4Iso, kH4Sco}) {
    const unsigned len = kind == kH4Acl ? 65535 : kind == kH4Iso ? 16383 : 255;
    Bytes bytes{kind,9,0x20,255};
    if (kind != kH4Sco) bytes.push_back(255);
    for (unsigned i = 0; i < len; ++i) bytes.push_back(uint8_t(i));
    Port p;
    Bytes wire;
    for (auto b : bytes) {
      CHECK(wire.empty());
      wire = p.send({b});
    }
    while (wire.size() < bytes.size()) {
      auto more = p.send();
      CHECK(!more.empty());
      wire.insert(wire.end(), more.begin(), more.end());
    }
    CHECK(wire == bytes && !p.endpoint.ownsTx());
    for (size_t at = 0; at < bytes.size();) {
      p.space = 0;
      at += p.offer(bytes.data() + at, bytes.size() - at);
      p.space = 7;
      at += p.offer(bytes.data() + at, bytes.size() - at);
    }
    p.space = 128;
    p.offer(nullptr, 0);
    CHECK(p.host == bytes);
  }
  Port p;
  p.reply({4,0x3e,4,1,0,7,0});
  CHECK(p.send({2,7,0x20,1,0,8}) == Bytes({2,7,0,1,0,8}));
  p.reply({4,5,4,0,7,0,0x13});
  CHECK(p.send({2,7,0x20,1,0,8}) == Bytes({2,7,0x20,1,0,8}));
}

static void codec()
{
  Port p;
  const auto select = command(0xfd02, {1,2,0,9,0});
  const auto link = Bytes{4,3,11,0,9,0,1,3,5,7,9,11,1,0};
  auto set = [](uint8_t h, uint8_t coding) {
    Bytes setup(17);
    setup[0] = h;
    setup[12] = coding;
    return command(0x428, setup);
  };
  auto choose = [&](const Bytes &cmd, uint8_t expected) {
    p.host.clear();
    CHECK(p.send(cmd).empty());
    p.reply();
    CHECK(p.host.size() >= 7 && p.host[6] == expected);
  };
  choose(select, 2);
  // The first wish for wide-band speech asks the controller itself, [v2] and then [v1].
  auto ask = [&](Bytes v2, Bytes v1, uint8_t expected) {
    p.endpoint = {};
    p.reset();
    p.reply(link);
    p.host.clear();
    CHECK(p.send(select) == command(0x100d));
    CHECK(p.send(command(0x1001)).empty());
    p.reply(v2);
    CHECK(p.host.empty() == !v1.empty());
    if (!v1.empty()) {
      CHECK(p.send() == command(0x100b));
      p.reply(v1);
    }
    CHECK(p.host == answer(0xfd02, expected, 1, expected ? Bytes{1,2} : Bytes{}));
    CHECK(p.send() == command(0x1001));
    p.reply(answer(0x1001));
  };
  ask(answer(0x100d, 0, 1, {1,5,2,0}), {}, 0);
  ask(answer(0x100d, 0, 1, {1,5,4,0}), {}, 0x11);
  ask(answer(0x100d, 0, 1, {2,2,3,5}), {}, 0x11);       // cut short
  ask(answer(0x100d, 1), answer(0x100b, 0, 1, {2,2,5,0}), 0);
  ask({4,15,4,1,1,13,16}, answer(0x100b, 0, 1, {1,2,0}), 0x11);
  ask(answer(0x100d, 1), answer(0x100b, 1), 0x11);
  // Read Local Supported Codecs v2 pairs each id with a transport mask.
  for (uint8_t transport : {1,4,8}) { // ACL, CIS and BIS do not establish eSCO
    p.reply(answer(0x100d, 0, 1, {1,5,transport,0}));
    choose(select, 0x11);
  }
  p.reply(answer(0x100d, 0, 1, {2,2,1,5,2,0}));
  choose(select, 0);
  p.reply(answer(0x100d, 0, 1, {1,5,4,0}));
  choose(select, 0x11);
  p.reply(answer(0x100b, 0, 1, {2,2,5,0}));
  choose(command(0xfd02,{1,3,0,9,0}), 0x11);
  choose(select, 0);
  auto check = [&](Bytes request, unsigned air, unsigned rate) {
    const bool accept = request[1] == 0x29;
    auto b = p.send(request);
    const size_t at = accept ? 18 : 14;
    CHECK(b.size() == at + 49 && b[at] == air && b[at + 5] == air);
    CHECK(le32(&b[at + 14]) == rate && le32(&b[at + 18]) == rate && !b[at + 40] && !b[at + 41]);
    CHECK(b[at + 22] == (air == 3 ? 3 : 4) && b[at + 27] == b[at + 22]);
    p.host.clear();
    p.reply({4,15,4,0x0c,1,b[1],4});
    CHECK(p.host == Bytes({4,15,4,0x0c,1,request[1],4}));
  };
  check(set(9,0x60), 5, 32000);
  check(set(8,0x60), 2, 16000);
  check(set(9,0x63), 5, 32000);
  check(set(8,0x63), 3, 8000);
  Bytes accept{1,3,5,7,9,11};
  accept.resize(21);
  accept[16] = 0x60;
  check(command(0x429, accept), 5, 32000);
  accept[16] = 0x63;
  check(command(0x429, accept), 3, 8000);
  accept[16] = 0x60;
  accept[0] ^= 1;
  check(command(0x429, accept), 2, 16000);
  choose(command(0xfdd0, {7,4,0,9,0}), 0);
  check(set(9,0x60), 2, 16000);
  check(set(9,0x63), 3, 8000);
  choose(command(0xfdd0, {7,4,1,9,0}), 0);
  check(set(9,0x63), 5, 32000);
  p.reply({4,5,4,0,9,0,19});
  choose(select, 2);
  p.reply(link);
  check(set(9,0x63), 3, 8000);
}

static void sessions()
{
  Port p;
  BtTtySession tty{};
  tty.open = true;
  CHECK(!bt_tty_session_attach(&tty));
  for (unsigned i = 0; i < 10; ++i) {
    CHECK(p.send({1,0x29}).empty());
    CHECK(bt_tty_session_close(&tty));
    bt_tty_session_closed(&tty, 0);
    p.reset();
    CHECK(bt_tty_session_request_on(&tty, true));
    tty.open = true;
    CHECK(bt_tty_session_result(&tty, 0) && !bt_tty_session_attach(&tty));
    CHECK(p.send(command(0xfe29, {1,2,1})) == command(0x2042, {1,1,0,0,0,0}));
    p.reply(answer(0x2042));
    CHECK(p.host == answer(0xfe29));
    CHECK(bt_tty_session_park(&tty) && tty.held);
    CHECK(bt_tty_session_resume(&tty) && bt_tty_session_result(&tty, 0));
    CHECK(!bt_tty_session_status(&tty, tty.generation));
  }
  CHECK(p.send(command(0xffff)).empty());
  CHECK(bt_tty_session_fault(&tty, EIO) && bt_tty_session_fault_finished(&tty));
  CHECK(bt_tty_session_read_status(&tty, tty.generation, false) == ESTALE);
  p.reset();
  CHECK(!bt_tty_session_close(&tty));
  tty.open = true;
  CHECK(bt_tty_session_request_on(&tty,true) && bt_tty_session_result(&tty,0));
  CHECK(!bt_tty_session_attach(&tty));
  p.reply();
  CHECK(p.host.empty() && p.send(command(0x0c03)) == command(0x0c03));
  // A second fault right after the first is no different.
  CHECK(bt_tty_session_fault(&tty, EIO) && bt_tty_session_read_status(&tty, tty.generation, false) == EAGAIN);
  CHECK(bt_tty_session_fault_finished(&tty) && bt_tty_session_read_status(&tty, tty.generation, false) == ESTALE);
}

static void interruptedFile()
{
  const auto reset = command(0x0c03);
  Port port;
  CHECK(port.send({4, 0xff, 4, 1, 3, 12, 0}).empty());
  CHECK(port.send(reset) == reset);
}

// bluetoothd's advertisement filters (W-672): Broadcom's LE_META 0xfce9, which this controller does not have. Each gets Unknown HCI
// Command, and bluetoothd then scans without a filter, so it still finds every device. Success would promise a filter that is not
// there. A paired LE keyboard comes back through the accept list and a pending connection, standard commands that go out as they are.
static void filters()
{
  Port p;
  const Bytes meta[] = {
    {0x1e},                      // RESET_ADV_MATCHING_RULES
    {0x35, 2},                   // CONFIG_ADV_MATCHING_ADDRESS_LIST, clear
    {0x38, 0, 0xa6, 0, 1, 2},    // ADD_ADV_MATCHING_RULE_ENHANCED
    {1, 0xab, 0x10, 0x24, 0},    // ENA_FEATURES
    {5, 2, 2},                   // ADV_PCF_FEATURE_SEL
  };
  for (const Bytes &m : meta) {
    p.host.clear();
    CHECK(p.send(command(0xfce9, m)).empty());   // nothing of it on the wire
    p.reply();
    CHECK(p.host == answer(0xfce9, 1, 1, {m[0], m.size() > 1 ? m[1] : uint8_t(0)}));
  }
  p.host.clear();
  const Bytes plain[] = {
    command(0x2041, {0,0,1,0,0xe0,1,0x30,0}),                  // 30 of 300 ms, passive, filter policy 0: every advertiser
    command(0x2042, {1,1,0,0,0,0}),
    command(0x2042, Bytes(6)),
    command(0x2011, {1,1,2,3,4,5,0xc6}),                       // LE Add Device To Filter Accept List
  };
  for (const Bytes &c : plain) {
    CHECK(p.send(c) == c);
    const uint16_t op = le16(&c[1]);
    p.reply(answer(op));
    CHECK(p.host == answer(op));
    p.host.clear();
  }
  // LE Create Connection to that list, whoever of it comes first: it waits in the controller.
  const Bytes wait = command(0x200d, {0x60,0,0x30,0,1,0,0,0,0,0,0,0,0,6,0,12,0,0,0,0x48,0,0,0,0,0}), started{4,0x0f,4,0,1,0x0d,0x20};
  CHECK(p.send(wait) == wait);
  p.reply(started);
  CHECK(p.host == started);
}

// bluetoothd sets up no link and no accept list again while its file lives (W-630). So the file goes on over a sleep only with a
// controller that kept its power, and with it both; a cut always ends it, whatever the controller had.
static void sleeps()
{
  for (const bool kept : {true, false}) {
    BtTtySession s{};
    CHECK(!bt_tty_session_park(&s));   // no file: nothing to keep
    s.open = true;
    CHECK(!bt_tty_session_attach(&s));
    const auto file = s.generation;
    if (kept) CHECK(bt_tty_session_park(&s) && s.held && s.attached);
    else CHECK(bt_tty_session_off(&s, ENETDOWN, kBtTtySuspended) && !s.held && !s.attached);
    CHECK(bt_tty_session_resume(&s));
    CHECK(bt_tty_session_status(&s, file) == (kept ? EAGAIN : EIO));
    CHECK(bt_tty_session_result(&s, 0));
    CHECK(bt_tty_session_status(&s, file) == (kept ? 0 : EIO));
    CHECK(bt_tty_session_read_status(&s, file, false) == (kept ? EAGAIN : ESTALE));
    if (kept) continue;
    CHECK(!bt_tty_session_close(&s) && !s.user_off);   // Bluetooth stays on, and the controller is ready
    s.open = true;
    CHECK(!bt_tty_session_attach(&s));
  }
  BtTtySession closed{};
  closed.open = true;
  CHECK(!bt_tty_session_attach(&closed) && bt_tty_session_close(&closed) && !bt_tty_session_park(&closed));
}

// Multi-advertising (0xFD48..0xFD4E) on a controller model with one legacy advertiser (sqlsec/Snapdragon-Hackintosh PR #120).
static void madv()
{
  struct Ctl {
    bool on = false, scan = false, haveAddr = false, mute = false, needSlow = false;
    uint8_t failOn = 0;
    uint8_t params[15] = {}, data[32] = {}, rsp[32] = {}, air[32] = {}, airType = 0;
    uint16_t airInt = 0;
    uint32_t starts = 0, cmds = 0, vsc = 0, rspSent = 0;
  };
  Port p;
  Ctl c;
  uint64_t t = 5000;
  p.endpoint.setNowMs(t);

  // One own command at a time, answered by the controller model (unless muted).
  const auto serve = [&]() {
    for (int guard = 0; guard < 16; ++guard) {
      const Bytes w = p.send();
      if (w.empty()) return;
      CHECK(w[0] == kH4Command && w.size() >= 4);
      const uint16_t op = le16(&w[1]);
      uint8_t st = 0;
      ++c.cmds;
      if ((op >> 10) == 0x3fu) ++c.vsc;
      if (op == 0x2005) {
        if (c.on || c.scan) st = 0x0c;
        else c.haveAddr = true;
      } else if (op == 0x2006) {
        const unsigned lo = w[4] | (w[5] << 8), hi = w[6] | (w[7] << 8);
        if (w[3] != 15 || c.on) st = w[3] != 15 ? 0x12 : 0x0c;
        else if (lo < 0x20 || hi > 0x4000 || lo > hi || w[8] > 4 || !(w[17] & 7)) st = 0x12;
        else if (c.needSlow && w[8] >= 2 && lo < 0xa0) st = 0x12;
        else if (w[9] == 1 && !c.haveAddr) st = 0x12;
        else std::memcpy(c.params, w.data() + 4, 15);
      } else if (op == 0x2008) {
        if (w[3] == 32) std::memcpy(c.data, w.data() + 4, 32);
        else st = 0x12;
      } else if (op == 0x2009) {
        if (w[3] == 32) { std::memcpy(c.rsp, w.data() + 4, 32); ++c.rspSent; }
        else st = 0x12;
      } else if (op == 0x200a) {
        if (w[4] && c.failOn) { st = c.failOn; c.failOn = 0; }
        else {
          if (w[4] && !c.on) {
            ++c.starts;
            std::memcpy(c.air, c.data, 32);
            c.airType = c.params[4];
            c.airInt = uint16_t(c.params[2] | (c.params[3] << 8));
          }
          c.on = w[4] != 0;
        }
      } else if (op == 0x200c) {
        c.scan = w[4] != 0;
      }
      if (c.mute) return;
      p.reply(answer(op, st));
    }
    CHECK(false);
  };
  const auto tick = [&](unsigned ms) {
    for (unsigned i = 0; i < ms; i += 50) {
      t += 50;
      p.endpoint.setNowMs(t);
      (void)p.endpoint.poll(t);
      serve();
    }
  };
  // A host vendor command: local reply only (the host never sees the controller's answers to our own steps).
  const auto vendor = [&](uint16_t op, const Bytes &args) {
    p.host.clear();
    CHECK(p.send(command(op, args)).empty());
    p.reply();
    CHECK(p.host.size() >= 7 && p.host[0] == 4 && p.host[1] == 14 && p.host[4] == uint8_t(op) && p.host[5] == uint8_t(op >> 8));
  };
  const auto create = [&](uint8_t type) {
    vendor(0xfd48, {type, 1, 2, 3, 4, 5, 0xc6});
    if (p.host[6] != 0) return uint8_t(0);
    CHECK(p.host.size() == 8 && p.host[2] == 5);
    return p.host[7];
  };
  const auto params = [&](uint8_t id, uint16_t iv, uint8_t type) {
    vendor(0xfd4a, {id, uint8_t(iv), uint8_t(iv >> 8), uint8_t(iv), uint8_t(iv >> 8), type, 7, 0});
    return p.host[6];
  };
  const auto data = [&](uint8_t id, uint8_t tag, uint16_t op = 0xfd4b) {
    Bytes a(33);
    a[0] = id; a[1] = 24; a[2] = 0x17; a[3] = 0xff; a[4] = 0x4c; a[5] = 0x00; a[6] = tag;
    vendor(op, a);
    return p.host[6];
  };
  const auto enable = [&](uint8_t id, uint8_t on) {
    vendor(0xfd4d, {id, on});
    return p.host[6];
  };
  const auto resetAll = [&]() {
    p.reset();
    p.endpoint.forgetHost();   // the daemon closed its file
    c = Ctl{};
    p.endpoint.setMadvEnabled(true);
    p.endpoint.setNowMs(t);
  };

  // One instance: what the host asked for goes on air and stays there.
  const uint8_t a = create(1u), b = create(1u), d = create(0u);
  CHECK(a == 1u && b == 2u && d == 3u && !c.on && c.cmds == 0u);
  CHECK(params(b, 0x30u, 3u) == 0u && data(b, 5u) == 0u && !c.on);
  CHECK(enable(b, 1u) == 0u);
  serve();
  CHECK(c.on && c.air[0] == 24u && c.air[5] == 5u && c.airType == 3u && c.airInt == 0x30u);
  CHECK(c.haveAddr && c.vsc == 0u && p.endpoint.stats().madvStarts >= 1u);
  // One instance on air needs no turn of the worker: poll() has nothing to do and the worker may wait for an interrupt.
  CHECK(p.endpoint.poll(t) == 0u && !p.endpoint.madvBusy());
  tick(3000u);
  CHECK(c.on && c.starts == 1u);
  // New data while on air is picked up, the same data again is not a restart.
  CHECK(data(b, 6u) == 0u);
  serve();
  CHECK(c.on && c.air[5] == 6u && c.starts == 2u);
  const uint32_t starts6 = c.starts;
  CHECK(data(b, 6u) == 0u);
  serve();
  CHECK(c.starts == starts6);

  // A system sleep turns the controller off and keeps the daemon's file open: the daemon goes on with the instance numbers it has
  // and creates none again. What was on air is on air again with no host command, and every number is still known.
  p.reset();
  c = Ctl{};
  tick(50u);
  CHECK(c.on && c.air[5] == 6u && c.airInt == 0x30u && c.haveAddr && c.starts == 1u);
  CHECK(params(b, 0x30u, 3u) == 0u && data(a, 9u) == 0u && data(d, 3u) == 0u && c.starts == 1u);

  // Two instances take turns; both intervals fit a dwell.
  CHECK(params(a, 0x122u, 0u) == 0u && data(a, 9u) == 0u && enable(a, 1u) == 0u);
  serve();
  unsigned seenA = 0, seenB = 0;
  for (unsigned i = 0; i < 40; ++i) {
    tick(50u);
    CHECK(c.on && c.airInt <= 0x60u);
    if (c.air[5] == 9u) { ++seenA; CHECK(c.airType == 0u); }
    else { ++seenB; CHECK(c.air[5] == 6u && c.airType == 3u); }
  }
  CHECK(seenA >= 12u && seenB >= 12u);
  CHECK(p.endpoint.poll(t) == 50u && p.endpoint.madvBusy());   // the rotation does
  // A host standard command between the rotation's own commands goes out and is answered once, in order.
  p.host.clear();
  const Bytes scanOn = command(0x200c, {1u, 0u});
  CHECK(p.send(scanOn) == scanOn);
  p.reply(answer(0x200c));
  CHECK(p.host == answer(0x200c));
  // A connectable instance sends the scan response data stored by 0xFD4C too.
  CHECK(enable(a, 0u) == 0u);
  serve();
  CHECK(c.on && c.air[5] == 6u && c.airInt == 0x30u);
  CHECK(enable(b, 0u) == 0u);
  serve();
  CHECK(!c.on);
  const uint32_t cmds = c.cmds;
  tick(2000u);
  CHECK(c.cmds == cmds);

  // Errors: bad handles and lengths are refused, a rejected enable is retried, a mute controller does not wedge.
  CHECK(enable(7u, 1u) == 0x12u && enable(0u, 1u) == 0x12u && params(b, 0x30u, 9u) == 0x12u);
  vendor(0xfd4b, {b});
  CHECK(p.host[6] == 0x12u);
  c.failOn = 0x0c;
  CHECK(enable(b, 1u) == 0u);
  serve();
  CHECK(!c.on && p.endpoint.stats().madvErrors == 1u && p.endpoint.stats().madvLastError == 0x0cu);
  tick(1200u);
  CHECK(c.on && c.air[5] == 6u);
  c.mute = true;
  CHECK(data(b, 8u) == 0u);
  const Bytes offWire = p.send();   // the off step is on the wire, unanswered
  CHECK(!offWire.empty() && offWire[0] == kH4Command);
  t += 600u;
  p.endpoint.setNowMs(t);
  (void)p.endpoint.poll(t);
  CHECK(p.endpoint.stats().madvErrors == 2u && p.endpoint.stats().madvLastError == 0xffu);
  p.reply(answer(0x200a, 0));   // the late answer to the timed-out step releases the channel-6 filter's command credit
  p.host.clear();
  c.on = false;
  c.mute = false;
  tick(1500u);
  CHECK(c.on && c.air[5] == 8u && p.endpoint.stats().madvErrors == 2u);

  // A central connects: the controller has stopped; only the host starts advertising again.
  Bytes conn(22);
  conn[0] = kH4Event; conn[1] = 0x3e; conn[2] = 19; conn[3] = 1; conn[4] = 0; conn[5] = 0x40; conn[7] = 1;
  c.on = false;
  p.reply(conn);
  tick(1000u);
  CHECK(!c.on);
  CHECK(enable(b, 1u) == 0u);
  serve();
  CHECK(c.on);
  // ... but not when we are the central.
  Bytes central = conn;
  central[7] = 0u;
  p.reply(central);
  const uint32_t startsCentral = c.starts;
  tick(300u);
  CHECK(c.on && c.starts >= startsCentral);

  // Removal, table limit, scan response data, reset, old non-connectable interval limit, off switch.
  vendor(0xfd49, {b});
  CHECK(p.host[6] == 0u);
  serve();
  CHECK(!c.on && enable(b, 1u) == 0x12u);
  for (unsigned i = 0; i < 6; ++i) CHECK(create(1u) != 0u);
  vendor(0xfd48, {1, 1, 2, 3, 4, 5, 0xc6});
  CHECK(p.host[6] == 0x07u && p.host.size() == 7);
  resetAll();
  CHECK(create(0u) == 1u && params(1u, 0x30u, 0u) == 0u && data(1u, 1u) == 0u && data(1u, 7u, 0xfd4c) == 0u);
  CHECK(enable(1u, 1u) == 0u);
  serve();
  CHECK(c.on && c.rspSent == 1u && c.rsp[0] == 24u && c.rsp[5] == 7u);
  resetAll();
  c.needSlow = true;
  CHECK(create(1u) == 1u && params(1u, 0x30u, 3u) == 0u && data(1u, 1u) == 0u && enable(1u, 1u) == 0u);
  serve();
  CHECK(c.on && c.airInt == 0xa0u);
  c.on = false;
  p.host.clear();
  CHECK(p.send(command(0x0c03)) == command(0x0c03));
  p.reply(answer(0x0c03));
  tick(1000u);
  CHECK(!c.on && create(1u) == 1u);
  resetAll();
  p.endpoint.setMadvEnabled(false);
  vendor(0xfd48, {1, 0, 0, 0, 0, 0, 0});
  CHECK(p.host[6] == 0x01u && p.host.size() == 9);
  CHECK(p.endpoint.poll(t) == 0u && !p.endpoint.madvBusy());
}

// Held scan commands, multi-step translated scans, standard credit waits and coexistence replays sleep until the controller replies.
static void workerSleep()
{
  CHECK(H4LeScanClamp::scanCommand(0x200b) && H4LeScanClamp::scanCommand(0x200c) &&
        H4LeScanClamp::scanCommand(0x2041) && H4LeScanClamp::scanCommand(0x2042) &&
        !H4LeScanClamp::scanCommand(0x1001) && !H4LeScanClamp::scanCommand(0xfdd0));

  Port p;
  const auto stop = command(0x2042, Bytes(6));
  const auto srsScan = command(0xfdd0, {4, 1, 1, 0, 1, 1, 0, 0x60, 0, 0x30, 0});
  const auto tail = command(0x1001);

  // 1. Standard scan disable in flight + translated SRS scan + another host command queued behind it in the tty FIFO:
  //    wireWork(..., hostQueued=true) must be false until 0x2042 completes, then true immediately.
  CHECK(p.send(stop) == stop);
  CHECK(p.send(srsScan).empty());
  p.queue.insert(p.queue.end(), tail.begin(), tail.end());
  CHECK(p.cursor < p.queue.size());
  CHECK(!p.endpoint.wireWork(p.coex, true));
  p.reply(answer(0x2042));
  CHECK(p.endpoint.wireWork(p.coex, true));
  // Step 1 of SRS scan (random address 0x2005) goes out; while awaiting 0x2005, worker sleeps even with tail queued.
  CHECK(p.send() == command(0x2005, {1, 2, 3, 4, 5, 6}));
  CHECK(!p.endpoint.wireWork(p.coex, true));
  p.reply(answer(0x2005));
  CHECK(p.endpoint.wireWork(p.coex, true));
  // Step 2 (0x2041 params) goes out -> sleeps until answer.
  CHECK(p.send() == command(0x2041, {1, 0, 1, 1, 0x60, 0, 0x30, 0}));
  CHECK(!p.endpoint.wireWork(p.coex, true));
  p.reply(answer(0x2041));
  CHECK(p.endpoint.wireWork(p.coex, true));
  // Step 3 (0x2042 enable) goes out -> sleeps until answer.
  CHECK(p.send() == command(0x2042, {1, 0, 0, 0, 0, 0}));
  CHECK(!p.endpoint.wireWork(p.coex, true));
  p.reply(answer(0x2042));
  // Now SRS scan completion is delivered and the queued tail command is ready to go out!
  CHECK(p.endpoint.wireWork(p.coex, true));
  CHECK(p.send() == tail);
  CHECK(!p.endpoint.wireWork(p.coex, false));
  p.reply(answer(0x1001));

  // 2. Standard command held in frame_ waiting for credit while another command sits in the tty FIFO: sleeps until reply.
  p.reset();
  const auto params = command(0x2041, {0, 0, 1, 1, 0x60, 0, 0x30, 0});
  const auto enable = command(0x2042, {1, 1, 0, 0, 0, 0});
  CHECK(p.send(params) == params);
  CHECK(p.send(enable).empty());
  p.queue.insert(p.queue.end(), tail.begin(), tail.end());
  CHECK(!p.endpoint.wireWork(p.coex, true));
  p.reply(answer(0x2041));
  CHECK(p.endpoint.wireWork(p.coex, true));
  CHECK(p.send() == enable);
  CHECK(p.send().empty());
  CHECK(!p.endpoint.wireWork(p.coex, false));
  p.reply(answer(0x2042));
  CHECK(p.endpoint.wireWork(p.coex, false));
  CHECK(p.send() == tail);
  p.reply(answer(0x1001));

  // 3. Channel-6 coexistence synthetic replay in flight (suppressPending == 1 -> !hostTxReady()): sleeps until reply.
  CHECK(p.send(stop) == stop);
  p.reply(answer(0x2042));
  CHECK(p.coex.needsReplay(true));
  uint8_t replay[H4LeScanClamp::kMaxSaved];
  CHECK(p.coex.nextReplay(true, replay, sizeof replay) > 0);
  CHECK(p.coex.suppressPending() == 1u && !p.coex.hostTxReady());
  CHECK(!p.endpoint.wireWork(p.coex, true));
  p.reply(answer(0x2041));
  CHECK(p.coex.suppressPending() == 0u && p.coex.hostTxReady());
}

// W-638: the daemon's word for the link with the sound, and where a stream's packets got lost.
static void audioWatch()
{
  Port p;
  const auto word = [&] { return p.endpoint.linkPriority(); };
  // Both dialects, both ways. The answer stays what it was: the chip has no such command.
  p.send(command(0xfdd0, {2,1,0x03,0x20,1,0,1,1}));
  p.reply();
  CHECK(p.host == answer(0xfdd0, 1, 1, {2,1}) && word().words == 1 && word().handle == 3 && word().high);
  p.reset();
  CHECK(p.send(command(0xfdd0, {2,1,3,0,0,0,1,0})).empty() && word().words == 2 && !word().high);
  p.reply();
  CHECK(p.send(command(0xfc57, {0x0b,0,2})).empty() && word().words == 3 && word().handle == 11 && word().high);
  p.reply();
  for (const Bytes &other : {Bytes{2,1,3,0}, Bytes{1,2,3,0,1}, Bytes{2,3,3,0,1}}) {   // too short, and two others
    CHECK(p.send(command(0xfdd0, other)).empty() && word().words == 3);
    p.reply();
  }
  CHECK(p.send(command(0xfc57, {11,0})).empty() && word().words == 3);

  const BtAudioWatch::Radio scan{true, false, false, 1}, quiet{false, true, true, 0};
  const auto text = [](const BtAudioWatch &w, uint64_t now) {
    char line[BtAudioWatch::kLine];
    const size_t n = w.format(line, sizeof line, now);
    CHECK(n == std::strlen(line));
    return std::string(line);
  };
  const auto sound = [](BtAudioWatch &w, uint64_t now, uint16_t handle = 3) {
    const uint8_t packet[] = {uint8_t(handle), 0x20, 2, 0, 9, 9};
    w.onHost(kH4Acl, packet, sizeof packet, now);
  };
  const auto done = [&](BtAudioWatch &w, uint64_t now, uint8_t count, uint8_t handle = 3) {
    const uint8_t event[] = {0x13, 9, 2, 0x40, 0, 5, 0, handle, 0, count, 0};
    w.onController(kH4Event, event, sizeof event, now, scan);
  };
  const auto flush = [](BtAudioWatch &w, uint64_t now, const BtAudioWatch::Radio &radio, uint8_t handle = 3) {
    const uint8_t event[] = {0x11, 2, handle, 0};
    w.onController(kH4Event, event, sizeof event, now, radio);
  };
  BtAudioWatch w;
  sound(w, 10);      // before the daemon's word nothing counts
  flush(w, 20, scan);
  CHECK(!w.publish(30) && text(w, 30) == "stream=0 streams=0 on-ms=0 packets=0 lost=0 bursts=0 feed=0@0/0 hold=0@0/0 wire=0@0/0 air=0@0/0");
  w.priority(3, true, 1000);
  CHECK(w.on() && w.publish(1000) && !w.publish(1999) && w.publish(2000));
  // One packet every 30 ms, done 10 ms later.
  for (uint64_t t = 2000; t < 2300; t += 30) {
    sound(w, t);
    sound(w, t + 1, 0x40);   // another link's
    done(w, t + 10, 1);
  }
  CHECK(text(w, 2300) == "stream=1 streams=1 on-ms=1300 packets=10 lost=0 bursts=0 feed=30@2030/0 hold=0@0/0 wire=0@0/0 air=10@2010/0");
  // The report of GitHub #64: three packets lost at .761, .789 and .876 while the controller had sound in its hands.
  for (uint64_t t : {2300, 2330, 2360, 2390, 2420}) sound(w, t);
  flush(w, 2461, scan);
  flush(w, 2470, scan, 0x40);
  CHECK(w.publish(2461) && w.lostPackets() == 1);
  done(w, 2462, 1);
  flush(w, 2489, scan);
  flush(w, 2576, quiet);
  done(w, 2577, 4);
  CHECK(text(w, 2600) == "stream=1 streams=1 on-ms=1600 packets=15 lost=3 bursts=1 feed=30@2030/0 hold=0@0/0 wire=0@0/0 "
                         "air=162@2462/2 | 2461:3 in 115 air 161 [scan le1]");
  // Nothing in its hands: the silence of an empty controller is no gap. More done than sent does no harm.
  done(w, 5000, 200);
  CHECK(text(w, 5000).find("air=162@2462/2 ") != std::string::npos);
  // A late feed, and a pause that is none.
  sound(w, 5001);
  sound(w, 5101);
  sound(w, 7101);
  CHECK(text(w, 7101).find("feed=100@5101/1 ") != std::string::npos);
  // Host bytes behind a command of ours; a slow write.
  w.held(true, 7200);
  w.held(true, 7222);   // still the same wait
  w.held(false, 7225);
  w.held(false, 7300);
  w.wrote(3, 7300);
  CHECK(text(w, 7300).find("hold=25@7225/1 wire=3@7300/0 ") != std::string::npos);
  // The losses of a second event, and only the last eight stay.
  for (unsigned i = 0; i < 9; ++i) flush(w, 10000 + 1000 * i, quiet);
  const std::string many = text(w, 20000);
  CHECK(std::count(many.begin(), many.end(), '|') == 8);
  CHECK(many.find("bursts=10 ") != std::string::npos && many.find(" 10000:") == std::string::npos &&
        many.find(" | 11000:1 in 0 air ") != std::string::npos && many.find(" | 18000:1 in 0 air ") != std::string::npos &&
        many.substr(many.size() - 13) == "[adv ch6 le0]");
  // The end: the other link's word is not ours; a second start is a second stream; a lost link ends it.
  w.priority(5, false, 20000);
  w.priority(3, true, 20000);
  CHECK(w.on());
  w.priority(3, false, 21000);
  CHECK(!w.on() && w.publish(21000) && !w.publish(99000) && text(w, 30000).find("stream=0 streams=1 on-ms=20000 ") == 0);
  sound(w, 21001);
  w.priority(3, true, 31000);
  const uint8_t gone[] = {5, 4, 0, 3, 0, 0x13};
  w.onController(kH4Event, gone, sizeof gone, 32000, scan);
  CHECK(!w.on() && text(w, 40000).find("stream=0 streams=2 on-ms=21000 ") == 0);
  // Cut short it still ends with a zero. The longest line fits.
  char small[20];
  CHECK(w.format(small, sizeof small, 0) == 19 && std::strlen(small) == 19);
  BtAudioWatch full;
  const uint64_t late = 9999999999999ull;
  full.priority(3, true, 1);
  full.held(true, 1);
  full.held(false, late);
  full.wrote(late, late);
  for (unsigned i = 0; i < 9; ++i) {
    sound(full, late + 5000 * i);
    for (unsigned k = 0; k < 2; ++k) flush(full, late + 5000 * i + 900 * k, {true, true, true, 16});
  }
  CHECK(text(full, 2 * late).size() + 1 < BtAudioWatch::kLine);
}

// W-660 (GitHub #60): what the LE links' timing is, what changed it, and which vendor commands the daemon did not get.
static void linkWatch()
{
  const auto text = [](const BtLinkWatch &w) {
    char line[BtLinkWatch::kLine];
    const size_t n = w.format(line, sizeof line);
    CHECK(n == std::strlen(line));
    return std::string(line);
  };
  const auto event = [](BtLinkWatch &w, uint64_t now, Bytes e) {
    e.insert(e.begin() + 1, uint8_t(e.size() - 1));
    w.onController(kH4Event, e.data(), e.size(), now);
  };
  // Peer address and resolvable addresses, invented: none may show.
  const Bytes address{0xa1,0xb2,0xc3,0xd4,0xe5,0xf6};
  const auto connected = [&](uint8_t sub, uint8_t handle, uint16_t interval, uint8_t status = 0) {
    Bytes e{0x3e, sub, status, handle, 0, 0, 1};
    for (int i = sub == 1 ? 1 : 3; i; --i) e.insert(e.end(), address.begin(), address.end());
    const Bytes rest{uint8_t(interval), uint8_t(interval >> 8), 4, 0, 0xf4, 1, 0};
    e.insert(e.end(), rest.begin(), rest.end());
    if (sub == 0x29) e.insert(e.end(), {0, 0, 0});
    return e;
  };
  const auto update = [](uint8_t handle, uint16_t interval, uint8_t latency, uint8_t status = 0) {
    return Bytes{0x3e, 3, status, handle, 0, uint8_t(interval), uint8_t(interval >> 8), latency, 0, 0xc8, 0};
  };
  const auto report = [](BtLinkWatch &w, uint64_t now, uint8_t handle, uint8_t flags = 0x20) {
    const uint8_t p[] = {handle, flags, 7, 0, 3, 0, 4, 0, 0x1b, 9, 0};
    w.onController(kH4Acl, p, sizeof p, now);
  };

  BtLinkWatch w;
  CHECK(!w.publish(1) && text(w) == "le=0 voice=0 changes=0 | refused: none");
  // The three forms of a connection, each with its numbers in its own place.
  for (const uint8_t sub : {uint8_t(1), uint8_t(0x0a), uint8_t(0x29)}) {
    BtLinkWatch one;
    event(one, 50, connected(sub, 0x40, 12));
    CHECK(text(one) == "le=1 voice=0 changes=1 | 040 15.00/4/5000@50 rx=0 | refused: none | 50 040 new 15.00/4/5000");
  }
  event(w, 1000, connected(0x0a, 0x40, 9));
  CHECK(w.publish(1000) && !w.publish(5000));
  event(w, 1001, connected(0x0a, 0x41, 24, 0x3e));   // failed: no link
  CHECK(!w.publish(5000));
  // Reports count, not the rest of one, and not another link's: a line a second while they come.
  report(w, 1100, 0x40);
  report(w, 1100, 0x40, 0x10);
  report(w, 1100, 0x0b);
  CHECK(w.publish(5001) && !w.publish(7000));
  report(w, 7000, 0x40);
  CHECK(w.publish(7000));
  report(w, 7500, 0x40);
  CHECK(!w.publish(7999) && w.publish(8000));
  CHECK(text(w) == "le=1 voice=0 changes=1 | 040 11.25/4/5000@1000 rx=3 | refused: none | 1000 040 new 11.25/4/5000");
  // A headset's voice link, then everyone who may ask for another interval, a change, and one that the pen did not take.
  event(w, 9000, {0x2c, 0, 0x42, 0, 1,2,3,4,5,6, 2, 12, 4, 60, 0, 60, 0, 3});
  const Bytes ask = command(0x2013, {0x40,0, 24,0, 40,0, 0,0, 0x2c,1, 0,0, 0,0});
  w.onHost(kH4Command, ask.data() + 1, ask.size() - 1, 9100);
  event(w, 9200, update(0x40, 40, 0));
  event(w, 9300, {0x3e, 6, 0x40, 0, 6, 0, 12, 0, 0, 0, 0x2c, 1});
  const uint8_t l2cap[] = {0x40, 0x20, 16, 0, 12, 0, 5, 0, 0x12, 7, 8, 0, 9, 0, 9, 0, 4, 0, 0x90, 1};
  w.onController(kH4Acl, l2cap, sizeof l2cap, 9400);
  event(w, 9500, update(0x40, 9, 4, 0x1a));
  event(w, 9600, {5, 0, 0x42, 0, 0x13});
  CHECK(text(w) == "le=1 voice=0 changes=8 | 040 50.00/0/2000@9200 rx=4 | refused: none | 1000 040 new 11.25/4/5000 | "
                   "9000 042 voice 12+4 | 9100 040 mac asks 30.00-50.00/0/3000 | 9200 040 now 50.00/0/2000 | "
                   "9300 040 peer asks 7.50-15.00/0/3000 | 9400 040 peer asks 11.25-11.25/4/4000 | 9500 040 kept, status 1a | "
                   "9600 042 voice off 13");
  // The priority: of which link, once for each time it changes.
  w.priority(0x40, true, 9700);
  w.priority(0x40, true, 9701);
  w.priority(0x40, false, 9702);
  CHECK(text(w).ends_with(" | 9700 040 priority up | 9702 040 priority down"));
  event(w, 9800, {5, 0, 0x40, 0, 8});
  CHECK(text(w).starts_with("le=0 voice=0 changes=11 | refused: none | ") && text(w).ends_with(" | 9800 040 gone 08"));
  // A reset of the controller leaves no link; what was seen stays.
  event(w, 9900, connected(1, 0x40, 6));
  CHECK(text(w).starts_with("le=1 "));
  event(w, 9901, {0x0e, 1, 3, 0x0c, 0});
  CHECK(text(w).starts_with("le=0 voice=0 changes=12 | refused: none | "));
  // Cut short anywhere, nothing is read past the end and nothing counts.
  BtLinkWatch cut;
  for (const Bytes &whole : {connected(1, 0x40, 12), connected(0x0a, 0x40, 12), update(0x40, 12, 0), Bytes{0x3e, 6, 0x40, 0, 6, 0, 12, 0, 0, 0, 0x2c, 1}})
    for (size_t n = 2; n < whole.size() - (whole[0] == 0x3e && whole[1] != 3 && whole[1] != 6); ++n)
      event(cut, 1, Bytes(whole.begin(), whole.begin() + long(n)));
  CHECK(text(cut) == "le=0 voice=0 changes=0 | refused: none");

  // The daemon's vendor commands through the endpoint: the answer is what it was, each is told once, and never a parameter.
  Port p;
  const auto refused = [&](uint16_t op, const Bytes &args) {
    const uint32_t before = p.endpoint.unknown().count;
    CHECK(p.send(command(op, args)).empty());
    p.reply();
    const StockH4::Unknown &u = p.endpoint.unknown();
    return u.count != before && w.refusedCommand(u.opcode, u.first, u.second);
  };
  CHECK(refused(0xfdd0, {2,1,0x40,0,1,0,1,1}) && p.host == answer(0xfdd0, 1, 1, {2,1}));
  CHECK(!refused(0xfdd0, {2,1,0x41,0,1,0,1,0}) && refused(0xfdd0, {2,3,0x40,0}) && refused(0xfd59, {0xa1,0xb2,0xc3}));
  CHECK(!refused(0xfd59, {0xd4,0xe5,0xf6}));
  CHECK(!refused(0xfc79, {}));   // one that is answered
  CHECK(text(w).find(" | refused: fdd0.02.01 fdd0.02.03 fd59 | ") != std::string::npos);
  // The longest line: every place full, and the newest change is still there.
  for (uint8_t h = 0; h < 12; ++h) event(w, 1ull << 40, connected(1, uint8_t(0xe0 + h), 3200));
  for (int i = 0; i < 1000; ++i) report(w, 1ull << 40, 0xe0);
  for (unsigned i = 0; i < 60; ++i) w.refusedCommand(0xfdd0, uint8_t(i), 0xff);
  const Bytes longest = command(0x2013, {0xff,0x0f, 0x80,0x0c, 0x80,0x0c, 0xf3,1, 0x80,0x0c, 0,0, 0,0});
  for (uint64_t i = 0; i < 20; ++i) w.onHost(kH4Command, longest.data() + 1, longest.size() - 1, (1ull << 40) + i);
  const std::string full = text(w);
  CHECK(full.size() < BtLinkWatch::kLine - 1 && full.ends_with("| 1099511627795 fff mac asks 4000.00-4000.00/499/32000"));
  CHECK(full.starts_with("le=8 ") && full.find(" ... |") != std::string::npos);
  std::printf("linkWatch: the longest line is %zu of %zu bytes\n", full.size(), BtLinkWatch::kLine);
}

int main()
{
  toggles();
  replies();
  filters();
  eventMask();
  linkReady();
  counters();
  addresses();
  largePackets();
  codec();
  sessions();
  interruptedFile();
  sleeps();
  madv();
  workerSleep();
  audioWatch();
  linkWatch();
  std::puts("stock_h4_host: 16 groups passed");
}
