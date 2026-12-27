// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline stock H4 endpoint. Only invented handles and payloads.
#include "StockH4.h"
#include "BtTtySession.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
  CHECK(p.host == answer(0xfdd0, 0x12, 1, {4,1}) && p.send().empty());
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
  multi[9] = multi[13] = multi[18] = multi[20] = 1;
  multi[21] = 96; multi[23] = 24;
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
    {0xfc79, {}, {0xb8,1,0,1,1,0}}, {0xfc5a, {}, {0xb8,1,0,0,0,0,0,0}}, {0xfdd0, {1,0x17}, {1,0x17,0xb8,0x79,1}},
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
  const auto mask = [](uint8_t b0, uint8_t b1, uint8_t b5) { return command(0x2001, {b0,b1,0,0,0,b5,0,0}); };
  CHECK(p.send(mask(31,0,1)) == mask(31,0,0));   // nothing known of the controller yet
  p.reply(answer(0x2001));
  p.reply(answer(0x2003, 0, 1, {0,16,0,0,0,0x65,0,0}));
  // The controller resets, the host's file does not close and the host does not ask again: what the controller can do stays known.
  for (unsigned i = 0; i < 3; ++i) {
    CHECK(p.send(mask(31,0,1)) == mask(31,16,0));
    p.reply(answer(0x2001));
    CHECK(p.send(mask(29,0,1)) == mask(29,0,0));   // no advertising reports wanted
    p.reply(answer(0x2001));
    if (i) p.reset();
    else p.reply(answer(0x0c03));
  }
  for (uint8_t responses : {0x08, 0x10}) {
    p.reply(answer(0x2003, 0, 1, {0,0,0,0,0,responses,0,0}));
    CHECK(p.send(mask(31,0,1)) == mask(31,0,1));
    p.reply(answer(0x2001));
  }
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
    CHECK(p.host.empty() && p.endpoint.wireWork() && p.send() == user);   // the host never sees the answer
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
    CHECK(le32(&b[at + 14]) == rate && !b[at + 40] && !b[at + 41]);
    p.host.clear();
    p.reply({4,15,4,0x0c,1,b[1],4});
    CHECK(p.host == Bytes({4,15,4,0x0c,1,request[1],4}));
  };
  check(set(9,0x60), 5, 32000);
  check(set(8,0x60), 2, 16000);
  check(set(9,0x63), 3, 8000);
  Bytes accept{1,3,5,7,9,11};
  accept.resize(21);
  accept[16] = 0x60;
  check(command(0x429, accept), 5, 32000);
  accept[0] ^= 1;
  check(command(0x429, accept), 2, 16000);
  choose(command(0xfdd0, {7,4,0,9,0}), 0);
  check(set(9,0x60), 2, 16000);
  p.reply({4,5,4,0,9,0,19});
  choose(select, 2);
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
    CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended) && tty.held);
    p.reset();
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
  for (const Bytes &frame : {reset, answer(0x0c03), Bytes{2,1,0,4,0,1,3,12,0},
                             Bytes{3,1,0,2,0,0}, Bytes{5,1,0,1,192,0}}) {
    for (size_t cut = 0; cut <= frame.size(); ++cut) {
      BtTtySession s{};
      s.open = true;
      CHECK(!bt_tty_session_attach(&s));
      auto &cursor = frame.front() == 4 ? s.rx : s.tx;
      bt_h4_track(&cursor, frame.data(), frame.size());
      for (size_t i = 0; i < cut; ++i) bt_h4_track(&cursor, &frame[i], 1);
      const bool split = cut && cut < frame.size();
      CHECK(bt_tty_session_off(&s, ENETDOWN, kBtTtySuspended) && s.held != split);
      CHECK(bt_tty_session_resume(&s) && bt_tty_session_result(&s, 0));
      CHECK(bt_tty_session_status(&s, s.generation) == (split ? EIO : 0));
      if (split) {
        CHECK(bt_tty_session_read_status(&s, s.generation, false) == ESTALE);
        CHECK(!bt_tty_session_close(&s));
        s.open = true;
        CHECK(!bt_tty_session_attach(&s));
        CHECK(bt_tty_session_off(&s, ENETDOWN, kBtTtySuspended) && s.held);
      }
    }
  }
}

int main()
{
  toggles();
  replies();
  eventMask();
  addresses();
  largePackets();
  codec();
  sessions();
  interruptedFile();
  std::puts("stock_h4_host: 8 groups passed");
}
