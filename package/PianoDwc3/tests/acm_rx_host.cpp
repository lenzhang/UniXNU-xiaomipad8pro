// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, 4a4b331af23104d4bddb3bf66a098994cd0b45b6,
// drivers/soc/usb/patches/usb-acm-rx.patch (acmRxScenarios), on this package's Dwc3FakeHal.h.
// What the host types into a serial port, packet by packet and without a zero-length packet after a whole one (Linux cdc_acm): each write
// reaches the reader at once, and a full receive ring holds the host off without losing a byte.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -I.. -I../../include acm_rx_host.cpp ../UsbIdentity.cpp -o /tmp/acm_rx_host && /tmp/acm_rx_host
#include "Dwc3FakeHal.h"

using namespace pianousb;
using namespace pianousb::test;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

struct Host : FakeHal {
  bool bounded = false;
  uint32_t position[32] = {};
  void rxData(unsigned port, const uint8_t *src, unsigned len)
  {
    FakeHal::rxData(port, src, len);
    if (bounded) { CHECK(len <= rxRoom); rxRoom -= len; }
  }
  // The core ends the transfer on a short packet or a full buffer. Returns the bytes it took before it ended or answered NAK.
  size_t bulkOut(unsigned phys, const std::string &data, unsigned mps)
  {
    size_t sent = 0;
    do {
      if (!eps[phys].active) break;
      uint32_t *t = trb(phys);
      const uint32_t room = trbResidual(t[2]), left = uint32_t(data.size() - sent), packet = left < mps ? left : mps;
      if (packet > room) { CHECK(!"a packet larger than the transfer"); break; }
      std::memcpy(at((uint64_t(t[1]) << 32 | t[0]) + position[phys]), data.data() + sent, packet);
      position[phys] += packet;
      sent += packet;
      t[2] = (t[2] & ~0xffffffu) | (room - packet);
      if (packet < mps || room == packet) {
        t[3] &= ~TRB_HWO;
        eps[phys].active = eps[phys].running = false;
        position[phys] = 0;
        epEvent(phys, EPT_XFER_COMPLETE);
        break;
      }
    } while (sent < data.size());
    return sent;
  }
};
using G = Gadget<Host>;

static void step(G &g) { g.poll(); g.pump(); }
static void request(Host &h, G &g, const std::string &setup)
{
  h.complete(0, setup);
  step(g);
  h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  h.complete(1);
  step(g);
}
static void enumerate(Host &h, G &g, uint32_t speed)
{
  h.hostReset();
  h.regs[DSTS] = (h.regs[DSTS] & ~7u) | speed;
  h.devEvent(DEVT_CONNECT_DONE);
  step(g);
  request(h, g, setupBytes(0, 5, 7, 0, 0));
  request(h, g, setupBytes(0, 9, 1, 0, 0));
  CHECK(g.configured());
}
static void start(Host &h, G &g)
{
  g.bind(&h, 3, kProduct, 0, true);
  h.regs[DSTS] = DSTS_DEVCTRLHLT;
  CHECK(g.init() && g.run(10));
}

int main()
{
  const unsigned out = physOf(bulkEp(1), false);
  for (const auto &[speed, mps] : {std::pair{SPEED_HS, 512u}, std::pair{SPEED_FS_48, 64u}}) {
    Host h;
    G g{};
    start(h, g);
    enumerate(h, g, speed);
    for (const unsigned bytes : {mps, 2 * mps, mps + 140, 1u}) {
      std::string line(bytes - 1, 'a');
      line += '\n';
      line[0] = '#';
      h.rx[1].clear();
      size_t sent = 0;
      for (unsigned turn = 0; sent < line.size() && turn < 32; ++turn) {
        const size_t took = h.bulkOut(out, line.substr(sent), mps);
        if (!took) break;
        sent += took;
        step(g);
      }
      if (h.rx[1] != line) std::printf("a %u byte write at %u bytes a packet: %zu bytes reached the reader\n", bytes, mps, h.rx[1].size());
      CHECK(h.rx[1] == line && h.eps[out].active);
    }
  }
  Host h;
  h.bounded = true;
  h.rxRoom = 1024;
  G g{};
  start(h, g);
  enumerate(h, g, SPEED_HS);
  const std::string first(512, '1'), second(512, '2'), third(128, '3');
  CHECK(h.bulkOut(out, first, 512) == 512);
  step(g);
  CHECK(h.bulkOut(out, second, 512) == 512);
  step(g);
  CHECK(h.rx[1] == first + second && !h.eps[out].active && h.bulkOut(out, third, 512) == 0);   // the ring is full: the host waits
  h.rxRoom = 511;
  step(g);
  CHECK(!h.eps[out].active);
  h.rxRoom = 512;
  step(g);
  CHECK(h.bulkOut(out, third, 512) == 128);
  step(g);
  CHECK(h.rx[1] == first + second + third);
  std::printf("acm_rx_host: %d failure(s)\n", failures);
  return failures != 0;
}
