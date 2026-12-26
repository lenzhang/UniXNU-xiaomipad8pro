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
  void reset()
  {
    endpoint.reset();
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
  CHECK(p.host == Bytes({4,15,4,12,1,0xd0,0xfd}) && p.send().empty());
}

static void replies()
{
  Port p;
  for (auto op : {0xfc79,0xfc5a,0xfc1a,0xffff,0xfdd0,0xfc01,0xfc1c}) {
    for (Bytes args : {Bytes{}, Bytes{1}, Bytes{1,23,9}}) {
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
  p.reset();
  p.space = 100;
  p.reply({2,3,0,4,0,8});
  CHECK(p.send(command(0xff00, {5,7})).empty());
  p.reply({4,3,1});
  CHECK(p.host == Bytes({2,3,0,4,0,8,4,3,1,4,14,6,1,0,255,1,5,7}));
  p.reset();
  const auto mask = command(0x2001, {31,0,0,0,0,0,0,0});
  CHECK(p.send(mask) == mask);
  p.reply(answer(0x2001));
  p.reply(answer(0x2003, 0, 1, {0,16,0,0,0,0,0,0}));
  CHECK(p.send(mask) == command(0x2001, {31,16,0,0,0,0,0,0}));
  p.reply(answer(0x2001));
  p.reply(answer(0x0c03));
  CHECK(p.send(mask) == mask);
  for (uint16_t op : {0x2003,0x1002,0x1001,0x0c5a,0x2035}) {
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
  p.reply(link);
  choose(select, 0x11);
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
  CHECK(!bt_tty_session_attach(&tty, 0));
  for (unsigned i = 0; i < 10; ++i) {
    CHECK(p.send({1,0x29}).empty());
    CHECK(bt_tty_session_close(&tty));
    bt_tty_session_closed(&tty, 0);
    p.reset();
    CHECK(bt_tty_session_request_on(&tty, true));
    tty.open = true;
    CHECK(bt_tty_session_result(&tty, 0) && !bt_tty_session_attach(&tty, i + 1));
    CHECK(p.send(command(0xfe29, {1,2,1})) == command(0x2042, {1,1,0,0,0,0}));
    p.reply(answer(0x2042));
    CHECK(p.host == answer(0xfe29));
    CHECK(bt_tty_session_off(&tty, ENETDOWN, kBtTtySuspended) && tty.held);
    p.reset();
    CHECK(bt_tty_session_resume(&tty) && bt_tty_session_result(&tty, 0));
    CHECK(!bt_tty_session_status(&tty, tty.generation));
  }
  CHECK(p.send(command(0xffff)).empty());
  CHECK(bt_tty_session_fault(&tty, EIO, 100) && bt_tty_session_fault_finished(&tty));
  CHECK(bt_tty_session_read_status(&tty, tty.generation, false) == ESTALE);
  p.reset();
  CHECK(!bt_tty_session_close(&tty));
  tty.open = true;
  CHECK(bt_tty_session_request_on(&tty,true) && bt_tty_session_result(&tty,0));
  CHECK(!bt_tty_session_attach(&tty,101));
  p.reply();
  CHECK(p.host.empty() && p.send(command(0x0c03)) == command(0x0c03));
  CHECK(bt_tty_session_fault(&tty,EIO,102) && !bt_tty_session_fault_finished(&tty));
  CHECK(bt_tty_session_read_status(&tty, tty.generation, false) == EIO);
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
      CHECK(!bt_tty_session_attach(&s, 1));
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
        CHECK(!bt_tty_session_attach(&s, 2));
        CHECK(bt_tty_session_off(&s, ENETDOWN, kBtTtySuspended) && s.held);
      }
    }
  }
}

int main()
{
  toggles();
  replies();
  largePackets();
  codec();
  sessions();
  interruptedFile();
  std::puts("stock_h4_host: 6 groups passed");
}
