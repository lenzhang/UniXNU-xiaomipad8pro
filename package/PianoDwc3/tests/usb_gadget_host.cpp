// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// Upstream portions and adaptations are recorded in UPSTREAM.hardening-1228.
// Host test of the PianoDwc3 gadget core (Dwc3Gadget.h + UsbDescriptors.h) against a model of the DWC3's command, TRB and
// event interface: enumeration as macOS does it, SET_ADDRESS timing, configuration, CDC-ACM class requests, bulk IN (with the
// zero-length packet rule) and OUT, stall of unknown requests, bus reset, full speed. Without the network function every
// descriptor is checked against the bytes of the ACM-only device as it was before the network function existed (golden FNV-1a
// sums); with it (piano-usb-net=1) the configuration is parsed as a host would, then the NCM requests, the alternate setting, the
// notifications, NTBs both ways (decoded by this file's own reading of NCM 1.0), the zero-length packet rule and the TX FIFO plan.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -I.. -I../../include -I../../PianoPower usb_gadget_host.cpp ../UsbIdentity.cpp -o /tmp/usb_gadget_host && /tmp/usb_gadget_host
#include "Dwc3FakeHal.h"
#include "../../PianoUsbHost/PortRole.h"
#include "../../PianoUsbHost/UsbHostHw.h"
#include "UsbHandoff.h"
#include "UsbIdle.h"
#include "UsbcPresence.h"
#include "../../common/UsbCompletionIrq.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace pianousb;
using namespace pianousb::dwc3;
using pianousb::test::FakeHal;
using pianousb::test::setupBytes;

static int failures;
static unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

using G = Gadget<FakeHal>;
static void step(G &g) { while (g.poll()) {} g.pump(); g.tick(); }

static void sendSetup(FakeHal &h, G &g, const std::string &s)
{
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
  h.complete(0, s);
  step(g);
}
static std::string controlIn(FakeHal &h, G &g, const std::string &s, bool *zlp = nullptr)
{
  sendSetup(h, g, s);
  CHECK(h.eps[1].active && h.trbType(1) == TRBCTL_CONTROL_DATA);
  if (!h.eps[1].active) return std::string();
  const std::string data = h.complete(1, std::string(), zlp);
  step(g);
  h.epEvent(0, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_STATUS3);
  h.complete(0);
  step(g);
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
  return data;
}
static void controlNoData(FakeHal &h, G &g, const std::string &s)
{
  sendSetup(h, g, s);
  CHECK(!h.eps[1].active);
  h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  CHECK(h.eps[1].active && h.trbType(1) == TRBCTL_CONTROL_STATUS2);
  h.complete(1);
  step(g);
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
}
static void controlOut(FakeHal &h, G &g, const std::string &s, const std::string &data)
{
  sendSetup(h, g, s);
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_DATA);
  CHECK(trbResidual(h.trb(0)[2]) % 64 == 0);
  h.complete(0, data);
  step(g);
  h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  CHECK(h.eps[1].active && h.trbType(1) == TRBCTL_CONTROL_STATUS3);
  h.complete(1);
  step(g);
}
static bool stalls(FakeHal &h, G &g, const std::string &s)
{
  const unsigned before = h.count(CMD_SETSTALL, 0);
  sendSetup(h, g, s);
  return h.count(CMD_SETSTALL, 0) == before + 1 && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP;
}

// FNV-1a of the ACM-only descriptors as built before the network function existed (UsbDescriptors.h at 51124fe): ports 1..3,
// full/high speed, configuration (2) and other-speed configuration (7).
static unsigned fnv(const std::string &s)
{
  unsigned v = 2166136261u;
  for (unsigned char c : s) { v ^= c; v *= 16777619u; }
  return v;
}
static unsigned goldenConfig(unsigned P, bool hs, unsigned type)
{
  static const unsigned table[3][2][2] = {{{0x102fcc00, 0x22e84d29}, {0x6e24ea95, 0x05949a00}},
                                          {{0xa18751ad, 0x8b2578a4}, {0xf60f9b49, 0xa3202b10}},
                                          {{0xee790aed, 0x2391d440}, {0x990bd944, 0x35fe847d}}};
  return table[P - 1][hs][type == 7];
}
static std::string desc(unsigned (*f)(uint8_t *, unsigned, unsigned, unsigned), unsigned a, unsigned b)
{
  uint8_t buf[512];
  return std::string(reinterpret_cast<const char *>(buf), f(buf, sizeof buf, a, b));
}
static void goldenDescriptors()
{
  uint8_t buf[512];
  for (unsigned P = 1; P <= 3; ++P)
    for (bool hs : {false, true})
      for (unsigned type : {2u, 7u}) {
        const unsigned n = configDescriptor(buf, sizeof buf, uint8_t(type), hs, P, false);
        CHECK(n == 9 + 66 * P && fnv(std::string(reinterpret_cast<const char *>(buf), n)) == goldenConfig(P, hs, type));
        const unsigned m = configDescriptor(buf, sizeof buf, uint8_t(type), hs, P, true);
        CHECK(m == 9 + 66 * P + kNetFunctionBytes && buf[2] == uint8_t(m) && buf[3] == uint8_t(m >> 8) && buf[4] == 2 * P + 2);
      }
  unsigned n = deviceDescriptor(buf, sizeof buf, kProduct);
  CHECK(fnv(std::string(reinterpret_cast<const char *>(buf), n)) == 0x12889be8);
  n = qualifierDescriptor(buf, sizeof buf);
  CHECK(fnv(std::string(reinterpret_cast<const char *>(buf), n)) == 0x25c0b27a);
  static const unsigned strings[7] = {0xa84732ed, 0xa9f877ff, 0xd1237a4b, 0x7932f33a, 0xec16bc07, 0x7b480db0, 0xa66a021b};
  for (unsigned i = 0; i < 10; ++i) {
    const std::string acm = desc(stringDescriptor, i, kStringCountAcm), all = desc(stringDescriptor, i, kStringCount);
    if (i < 7) CHECK(fnv(acm) == strings[i] && acm == all);
    else CHECK(acm.empty() && (i < kStringCount) == !all.empty());
  }
}

// The host's end of NCM, written from the spec for this test: an NTB16 with the NDP right after the header (the layout hosts
// commonly send), and a strict reader of what the device sends (the alignment it advertises in GET_NTB_PARAMETERS).
static void put16(std::string &b, size_t at, unsigned v) { b[at] = char(v); b[at + 1] = char(v >> 8); }
static unsigned get16(const std::string &b, size_t at) { return uint8_t(b[at]) | uint8_t(b[at + 1]) << 8; }
static unsigned get32(const std::string &b, size_t at) { return get16(b, at) | get16(b, at + 2) << 16; }
static std::string hostNtb(const std::vector<std::string> &frames, unsigned sequence)
{
  std::string b(12 + 8 + 4 * (frames.size() + 1), '\0');
  std::vector<std::pair<unsigned, unsigned>> at;
  for (const std::string &f : frames) {
    while (b.size() % 4) b.push_back('\0');
    at.emplace_back(unsigned(b.size()), unsigned(f.size()));
    b += f;
  }
  b.replace(0, 4, "NCMH");
  put16(b, 4, 12);
  put16(b, 6, sequence);
  put16(b, 8, unsigned(b.size()));
  put16(b, 10, 12);
  b.replace(12, 4, "NCM0");
  put16(b, 16, unsigned(8 + 4 * (frames.size() + 1)));
  put16(b, 18, 0);
  for (size_t i = 0; i < at.size(); ++i) { put16(b, 20 + 4 * i, at[i].first); put16(b, 22 + 4 * i, at[i].second); }
  return b;
}
static bool deviceNtb(const std::string &b, std::vector<std::string> &frames, unsigned *sequence)
{
  if (b.size() < 12 || b.compare(0, 4, "NCMH") || get16(b, 4) != 12 || get16(b, 8) != b.size()) return false;
  *sequence = get16(b, 6);
  const unsigned ndp = get16(b, 10);
  if (ndp % 4 || ndp + 16 > b.size() || b.compare(ndp, 4, "NCM0") || get16(b, ndp + 6) != 0) return false;
  const unsigned length = get16(b, ndp + 4);
  if (length < 16 || length % 4 || ndp + length > b.size()) return false;
  for (unsigned e = ndp + 8; e + 4 <= ndp + length; e += 4) {
    const unsigned at = get16(b, e), n = get16(b, e + 2);
    if (!at && !n) return true;
    if (at % 4 || at < 12 || at + n > ndp) return false;
    frames.push_back(b.substr(at, n));
  }
  return false;
}
static std::string bytes(unsigned n, unsigned seed)
{
  std::string s(n, '\0');
  for (unsigned i = 0; i < n; ++i) s[i] = char(seed + 13 * i);
  return s;
}
static std::string le32(unsigned v) { return std::string{char(v), char(v >> 8), char(v >> 16), char(v >> 24)}; }

// The network function on a configured device of P ports, as a Mac would drive it: the configuration read as a host parses it,
// the NCM requests, SET_INTERFACE(data, 1), the notifications, NTBs both ways, flow control, alternate 0 again.
static void netScenario(FakeHal &h, G &g, unsigned P)
{
  const uint16_t comm = uint16_t(2 * P), data = uint16_t(2 * P + 1);
  // The configuration as a host parses it: the IAD, the communications interface and its functional descriptors, the data
  // interface's two alternates.
  {
    const std::string c = controlIn(h, g, setupBytes(0x80, 6, 0x0200, 0, 0xffff));
    unsigned at = 0, iface = 0xff, alt = 0, seen = 0, ethernetMac = 0, segment = 0;
    bool iad = false, header = false, unionOk = false, ncmOk = false, notify = false, alt0 = false, alt1 = false, bulkIn = false, bulkOut = false;
    while (at + 2 <= c.size()) {
      const unsigned len = uint8_t(c[at]), type = uint8_t(c[at + 1]);
      const auto u = [&](unsigned i) { return unsigned(uint8_t(c[at + i])); };
      if (type == 11 && u(2) == comm) iad = u(3) == 2 && u(4) == 0x02 && u(5) == 0x0d && u(6) == 0 && u(7) == kStrNet;
      if (type == 4) {
        iface = u(2);
        alt = u(3);
        if (iface == comm) CHECK(alt == 0 && u(4) == 1 && u(5) == 0x02 && u(6) == 0x0d && u(7) == 0);
        if (iface == data) {
          CHECK(u(5) == 0x0a && u(6) == 0 && u(7) == 0x01);
          if (alt == 0) alt0 = u(4) == 0;
          if (alt == 1) alt1 = u(4) == 2;
        }
      }
      if (type == 0x24 && iface == comm) {
        ++seen;
        if (u(2) == 0x00) header = len == 5 && (u(3) | u(4) << 8) == 0x0110;
        if (u(2) == 0x06) unionOk = len == 5 && u(3) == comm && u(4) == data;
        if (u(2) == 0x0f) { CHECK(len == 13); ethernetMac = u(3); segment = u(8) | u(9) << 8; }
        if (u(2) == 0x1a) ncmOk = len == 6 && (u(3) | u(4) << 8) == 0x0100 && u(5) == 0x01;
      }
      if (type == 5 && iface == comm) notify = u(2) == 0x80 + kNetNotifyEp && u(3) == 3 && (u(4) | u(5) << 8) == kNotifyMps && u(6) == 9;
      if (type == 5 && iface == data) {
        CHECK(alt == 1);
        if (u(2) == kNetBulkEp) bulkOut = u(3) == 2 && (u(4) | u(5) << 8) == 512;
        if (u(2) == 0x80 + kNetBulkEp) bulkIn = u(3) == 2 && (u(4) | u(5) << 8) == 512;
      }
      at += len;
    }
    CHECK(iad && header && unionOk && ncmOk && notify && alt0 && alt1 && bulkIn && bulkOut && seen == 4);
    CHECK(ethernetMac == kStrNetMac && segment == 1514);
  }
  // NCM requests.
  std::string p = controlIn(h, g, setupBytes(0xa1, ncm::GET_NTB_PARAMETERS, 0, comm, 28));
  CHECK(p.size() == 28 && get16(p, 0) == 28 && get16(p, 2) == 1 && get32(p, 4) == ncm::kNtbMax && get16(p, 8) == 4 && get16(p, 12) == 4 &&
        get32(p, 16) == ncm::kNtbMax && get16(p, 20) == 4 && get16(p, 24) == 4);
  CHECK(get16(controlIn(h, g, setupBytes(0xa1, ncm::GET_NTB_FORMAT, 0, comm, 2)), 0) == 0);
  controlNoData(h, g, setupBytes(0x21, ncm::SET_NTB_FORMAT, 0, comm, 0));
  CHECK(stalls(h, g, setupBytes(0x21, ncm::SET_NTB_FORMAT, 1, comm, 0)));   // no NTB32
  CHECK(get32(controlIn(h, g, setupBytes(0xa1, ncm::GET_NTB_INPUT_SIZE, 0, comm, 4)), 0) == ncm::kNtbMax);
  // Zero and undersized values select dwNtbInMaxSize (6.2.7); oversized values are capped there.
  const struct { unsigned asked, kept; } sizes[] = {
    {0, ncm::kNtbMax}, {100, ncm::kNtbMax}, {4096, 4096}, {8192, 8192}, {16384, 16384}, {65536, ncm::kNtbMax}};

  for (const auto &s : sizes) {
    controlOut(h, g, setupBytes(0x21, ncm::SET_NTB_INPUT_SIZE, 0, comm, 4), le32(s.asked));
    CHECK(get32(controlIn(h, g, setupBytes(0xa1, ncm::GET_NTB_INPUT_SIZE, 0, comm, 4)), 0) == s.kept);
  }
  controlOut(h, g, setupBytes(0x21, ncm::SET_NTB_INPUT_SIZE, 0, comm, 8), le32(ncm::kNtbMax) + le32(0));   // with wNtbInMaxDatagrams
  CHECK(g.netStats.ntbInSize == ncm::kNtbMax);
  CHECK(stalls(h, g, setupBytes(0x21, ncm::SET_NTB_INPUT_SIZE, 0, comm, 2)));
  controlNoData(h, g, setupBytes(0x21, ncm::SET_ETHERNET_PACKET_FILTER, 0x000e, comm, 0));
  CHECK(g.netStats.filter == 0x000e);
  controlNoData(h, g, setupBytes(0x21, ncm::SET_CRC_MODE, 0, comm, 0));
  CHECK(stalls(h, g, setupBytes(0x21, ncm::SET_CRC_MODE, 1, comm, 0)));
  CHECK(get16(controlIn(h, g, setupBytes(0xa1, ncm::GET_MAX_DATAGRAM_SIZE, 0, comm, 2)), 0) == 1514);
  CHECK(controlIn(h, g, setupBytes(0xa1, ncm::GET_NET_ADDRESS, 0, comm, 6)) == std::string(reinterpret_cast<const char *>(kNetHostMac), 6));
  controlOut(h, g, setupBytes(0x21, ncm::SET_ETHERNET_MULTICAST_FILTERS, 2, comm, 12), std::string(12, '\x01'));
  CHECK(stalls(h, g, setupBytes(0xa1, ncm::GET_ETHERNET_STATISTIC, 1, comm, 4)));
  CHECK(stalls(h, g, setupBytes(0x21, 0x22, 3, data, 0)));   // no class requests on the data interface
  CHECK(controlIn(h, g, setupBytes(0x81, 0x0a, 0, data, 1)) == std::string(1, '\0'));
  CHECK(stalls(h, g, setupBytes(0x01, 0x0b, 2, data, 0)));   // no alternate 2
  CHECK(stalls(h, g, setupBytes(0x01, 0x0b, 1, comm, 0)));   // the communications interface has one
  CHECK(stalls(h, g, setupBytes(0x02, 1, 0, 0x88, 0)));       // HALT on a bulk endpoint of alternate 0: not there yet

  // SET_INTERFACE(data, 1): the bulk pair configured in the SETUP stage, the link and the transfers after the status stage.
  const unsigned links = h.linkEvents;
  sendSetup(h, g, setupBytes(0x01, 0x0b, 1, data, 0));
  const FakeHal::Cmd *o = h.last(CMD_SETEPCONFIG, kNetOutPhys), *i = h.last(CMD_SETEPCONFIG, kNetInPhys);
  CHECK(o && ((o->p0 >> 1) & 3) == EP_BULK && ((o->p0 >> 3) & 0x7ff) == 512 && ((o->p0 >> 17) & 0x1f) == 0 && ((o->p1 >> 25) & 0x1f) == kNetOutPhys);
  CHECK(i && ((i->p0 >> 1) & 3) == EP_BULK && ((i->p0 >> 17) & 0x1f) == kNetBulkEp && ((i->p1 >> 25) & 0x1f) == kNetInPhys);
  CHECK((h.regs[DALEPENA] & (1u << kNetOutPhys | 1u << kNetInPhys)) == (1u << kNetOutPhys | 1u << kNetInPhys));
  CHECK(!h.linkUp && h.linkEvents == links && !h.eps[kNetOutPhys].active);
  h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  h.complete(1);
  step(g);
  CHECK(h.linkUp && h.linkBps == 480000000 && g.netLinkUp() && g.netStats.alt == 1);
  CHECK(controlIn(h, g, setupBytes(0x81, 0x0a, 0, data, 1)) == std::string(1, '\1'));
  // The notifications: ConnectionSpeedChange (16 bytes), then NetworkConnection (8), each one transfer, then nothing.
  CHECK(h.eps[kNetNotifyPhys].active);
  const std::string n1 = h.complete(kNetNotifyPhys);
  step(g);
  CHECK(n1.size() == 16 && uint8_t(n1[0]) == 0xa1 && uint8_t(n1[1]) == 0x2a && get16(n1, 2) == 0 && get16(n1, 4) == comm &&
        get16(n1, 6) == 8 && get32(n1, 8) == 480000000 && get32(n1, 12) == 480000000);
  CHECK(h.eps[kNetNotifyPhys].active);
  const std::string n2 = h.complete(kNetNotifyPhys);
  step(g);
  CHECK(n2.size() == 8 && uint8_t(n2[0]) == 0xa1 && n2[1] == 0 && get16(n2, 2) == 1 && get16(n2, 4) == comm && get16(n2, 6) == 0);
  CHECK(!h.eps[kNetNotifyPhys].active && g.netStats.notifications == 2);

  // A host clearing the halt of the bulk pair with the OUT transfer queued: END TRANSFER first, then CLEARSTALL, then queued again.
  CHECK(h.eps[kNetOutPhys].active);
  {
    const auto lastIndex = [&](uint32_t command, unsigned phys) {
      for (size_t k = h.cmds.size(); k-- > 0;) if (h.cmds[k].command == command && h.cmds[k].phys == phys) return long(k);
      return -1L;
    };
    const unsigned ends = h.count(CMD_ENDTRANSFER, kNetOutPhys);
    controlNoData(h, g, setupBytes(0x02, 1, 0, kNetBulkEp, 0));
    CHECK(h.count(CMD_ENDTRANSFER, kNetOutPhys) == ends + 1 && lastIndex(CMD_ENDTRANSFER, kNetOutPhys) < lastIndex(CMD_CLEARSTALL, kNetOutPhys));
    CHECK(h.eps[kNetOutPhys].active);
  }
  // From the host: an NTB of three frames; the OUT transfer is a whole NTB (64 KiB) and is queued again.
  CHECK(h.eps[kNetOutPhys].active && trbResidual(h.trb(kNetOutPhys)[2]) == ncm::kNtbMax);
  CompletionIrqRoute irq;
  CompletionHandler device = [] {};
  CHECK(irq.bind(device) && irq.arm(device, true));
  h.wr(GEVNTSIZ, Layout::kEventBytes);
  const auto serviceIrq = [&] {
    const uint32_t size = h.rd(GEVNTSIZ);
    CHECK(dwc3IrqAction(h.rd(GEVNTCOUNT), size) == IrqAction::mask);
    const auto handler = irq.select();
    CHECK(handler == device);
    if (!handler) return;
    h.wr(GEVNTSIZ, size | GEVNTSIZ_INTMASK);
    irq.complete();
    step(g);
    CHECK(h.rd(GEVNTCOUNT) == 0);
    h.wr(GEVNTSIZ, size);
  };
  const std::vector<std::string> in = {bytes(98, 1), bytes(1514, 2), bytes(42, 3)};
  h.complete(kNetOutPhys, hostNtb(in, 0));
  CHECK(h.netRx.empty());
  serviceIrq();
  CHECK(h.netRx == in && h.netDone == 1 && g.netStats.rxFrames == 3 && g.netStats.rxNtbs == 1 && h.eps[kNetOutPhys].active);
  h.complete(kNetOutPhys, std::string("NCMX") + std::string(60, '\0'));   // not an NTB: counted, nothing delivered
  step(g);
  CHECK(h.netRx.size() == 3 && g.netStats.ntbErrors == 1 && h.eps[kNetOutPhys].active);
  h.complete(kNetOutPhys, std::string());   // a zero-length packet: nothing
  step(g);
  CHECK(g.netStats.rxNtbs == 2 && g.netStats.ntbErrors == 1 && h.eps[kNetOutPhys].active);
  h.netRoom = 1000;   // no room for a whole NTB: no transfer queued, then the frame that does not fit is dropped
  h.complete(kNetOutPhys, hostNtb({bytes(1200, 4)}, 1));
  step(g);
  for (unsigned queued = 1; queued < Layout::kNetSlots && h.eps[kNetOutPhys].active; ++queued) {
    h.complete(kNetOutPhys);
    step(g);
  }
  CHECK(!h.eps[kNetOutPhys].active && g.netStats.rxDrops == 1 && h.netRx.size() == 3);
  h.netRoom = 1u << 20;
  step(g);
  CHECK(h.eps[kNetOutPhys].active);

  // Two NTBs can share a completion when the first ends on a full USB packet.
  const std::string first = bytes(484, 21), second = bytes(61, 22);
  const std::string packet = hostNtb({first}, 2);
  CHECK(packet.size() == 512);
  std::string last = hostNtb({second}, 3);
  put16(last, 8, 0);   // this block runs to the short packet at the end of the transfer
  h.netRx.clear();
  const unsigned ntbs = g.netStats.rxNtbs, done = h.netDone;
  h.complete(kNetOutPhys, packet + last);
  step(g);
  CHECK((h.netRx == std::vector<std::string>{first, second}));
  CHECK(g.netStats.rxNtbs == ntbs + 2 && h.netDone == done + 1 && g.netStats.ntbErrors == 1);

  // To the host: queued frames go out as one NTB16, decoded here as a host would; the next NTB has the next sequence number.
  const std::vector<std::string> out = {bytes(60, 5), bytes(1514, 6), bytes(100, 7)};
  for (const std::string &f : out) h.netTx.push_back(f);
  step(g);
  CHECK(h.eps[kNetInPhys].active);
  bool zlp = true;
  std::string block = h.complete(kNetInPhys, std::string(), &zlp);
  serviceIrq();
  std::vector<std::string> frames;
  unsigned sequence = 99;
  CHECK(deviceNtb(block, frames, &sequence) && frames == out && sequence == 0 && !zlp && h.netTx.empty());
  // A block of exactly 512 bytes (one 484-byte frame) ends on a packet boundary: a zero-length packet follows.
  h.netTx.push_back(bytes(484, 8));
  step(g);
  block = h.complete(kNetInPhys, std::string(), &zlp);
  step(g);
  frames.clear();
  CHECK(block.size() == 512 && zlp && deviceNtb(block, frames, &sequence) && sequence == 1 && g.netStats.zlps == 1);
  // The host's NTB input size bounds the blocks: 2048 takes 1000 + 1016 bytes exactly (no zero-length packet: it is the size the
  // host reads), and two full frames go in two blocks.
  controlOut(h, g, setupBytes(0x21, ncm::SET_NTB_INPUT_SIZE, 0, comm, 4), le32(2048));
  h.netTx.push_back(bytes(1000, 9));
  h.netTx.push_back(bytes(1016, 10));
  step(g);
  block = h.complete(kNetInPhys, std::string(), &zlp);
  step(g);
  frames.clear();
  CHECK(block.size() == 2048 && !zlp && deviceNtb(block, frames, &sequence) && frames.size() == 2 && sequence == 2);
  h.netTx.push_back(bytes(1514, 11));
  h.netTx.push_back(bytes(1514, 12));
  step(g);
  block = h.complete(kNetInPhys, std::string(), &zlp);
  step(g);
  frames.clear();
  CHECK(deviceNtb(block, frames, &sequence) && frames.size() == 1 && frames[0] == bytes(1514, 11) && sequence == 3 && block.size() <= 2048);
  CHECK(h.eps[kNetInPhys].active);
  block = h.complete(kNetInPhys, std::string(), &zlp);
  step(g);
  frames.clear();
  CHECK(deviceNtb(block, frames, &sequence) && frames.size() == 1 && frames[0] == bytes(1514, 12) && sequence == 4 && h.netTx.empty());
  CHECK(g.netStats.txNtbs == 5 && g.netStats.txFrames == 8);

  // Alternate 0: the bulk pair goes, the link goes down after the status stage, the function is reset (input size, sequence).
  h.netTx.push_back(bytes(70, 13));
  step(g);
  CHECK(h.eps[kNetInPhys].active);
  controlNoData(h, g, setupBytes(0x01, 0x0b, 0, data, 0));
  CHECK(!h.linkUp && !h.eps[kNetInPhys].active && !h.eps[kNetOutPhys].active && !(h.regs[DALEPENA] & (1u << kNetOutPhys | 1u << kNetInPhys)));
  CHECK(g.netStats.ntbInSize == ncm::kNtbMax && g.netStats.alt == 0);
  CHECK(controlIn(h, g, setupBytes(0x81, 0x0a, 0, data, 1)) == std::string(1, '\0'));
  // And back to 1: link up again, both notifications again, the sequence starts at 0.
  controlNoData(h, g, setupBytes(0x01, 0x0b, 1, data, 0));
  CHECK(h.linkUp && h.eps[kNetNotifyPhys].active);
  h.complete(kNetNotifyPhys);
  step(g);
  h.complete(kNetNotifyPhys);
  step(g);
  h.netTx.push_back(bytes(70, 14));
  step(g);
  block = h.complete(kNetInPhys, std::string(), &zlp);
  step(g);
  frames.clear();
  CHECK(deviceNtb(block, frames, &sequence) && sequence == 0 && frames.size() == 1 && g.netStats.notifications == 4);
  // Alternate 0 while a notification is still unread: it is withdrawn (a stale "connected"), nothing more is sent; back to 1.
  controlNoData(h, g, setupBytes(0x01, 0x0b, 0, data, 0));
  controlNoData(h, g, setupBytes(0x01, 0x0b, 1, data, 0));
  CHECK(h.eps[kNetNotifyPhys].active && h.linkUp);
  controlNoData(h, g, setupBytes(0x01, 0x0b, 0, data, 0));
  CHECK(!h.eps[kNetNotifyPhys].active && !h.linkUp);
  step(g);
  CHECK(!h.eps[kNetNotifyPhys].active);
  controlNoData(h, g, setupBytes(0x01, 0x0b, 1, data, 0));
  CHECK(h.linkUp && h.eps[kNetNotifyPhys].active);
  // The ACM ports kept working throughout: port 0's bulk OUT is still queued.
  CHECK(h.eps[physOf(bulkEp(0), false)].active);
}

// The whole scenario for a device of P ports (2: piano-usb-hid off, the device as it has always been; 3: with the input port),
// without and with the network function.
static void scenario(unsigned P, bool net, bool quiet)
{
  FakeHal h;
  h.quiet = quiet;
  G g{};
  g.bind(&h, P, kProduct, 1000, net);
  h.regs[DSTS] = DSTS_DEVCTRLHLT;
  h.regs[GTXFIFOSIZ0] = 0x43;   // EP0's FIFO as the firmware leaves it (T1)
  TxFifoPlan plan;
  if (net) {
    const uint8_t packets[16] = {0, 1, 4, 1, 4, uint8_t(P == 3), uint8_t(P == 3 ? 4 : 0), 1, 12};
    plan = planTxFifos(packets, 16, h.regs[GTXFIFOSIZ0], 3462, 8, true);
    CHECK(!plan.error);
    g.setTxFifoPlan(plan);
  }
  uint32_t waited = 1;
  CHECK(g.softReset(true, &waited) && waited == 0);
  CHECK(g.init());
  CHECK(h.regs[GTXFIFOSIZ0] == 0x43);
  for (unsigned n = 1; n < 16; ++n) {   // the plan's FIFOs only, and nothing at all without the network function
    const bool written = h.regs.count(GTXFIFOSIZ0 + 4 * n) != 0;
    CHECK(written == (net && plan.value[n] != 0));
    if (written) CHECK(h.regs[GTXFIFOSIZ0 + 4 * n] == plan.value[n]);
  }
  CHECK((h.regs[GCTL] & GCTL_PRTCAPDIR_MASK) == GCTL_PRTCAP_DEVICE);
  CHECK((h.regs[DCFG] & DCFG_DEVSPD_MASK) == DCFG_SPEED_HS && !(h.regs[DCFG] & DCFG_LPM_CAP));
  CHECK(h.regs[GEVNTADRLO] == uint32_t(h.base) && h.regs[GEVNTADRHI] == uint32_t(h.base >> 32));
  CHECK(h.regs[GEVNTSIZ] == (GEVNTSIZ_INTMASK | 4096));
  CHECK(h.count(CMD_DEPSTARTCFG, 0) == 1 && h.count(CMD_SETEPCONFIG, 0) == 1 && h.count(CMD_SETEPCONFIG, 1) == 1);
  for (unsigned phys = 0; phys < kPhys; ++phys)
    CHECK(h.count(CMD_SETTRANSFRESOURCE, phys) == (phys < 2 + 4 * P || (net && phys >= kNetNotifyPhys) ? 1u : 0u));
  CHECK(h.regs[DALEPENA] == 3);
  CHECK(g.run(10));
  CHECK((h.regs[DCTL] & DCTL_RUN_STOP) && !(h.regs[DSTS] & DSTS_DEVCTRLHLT));
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP && trbResidual(h.trb(0)[2]) == 8);

  // A host attaches at high speed.
  h.devEvent(DEVT_RESET);
  h.regs[DSTS] = (h.regs[DSTS] & ~7u) | SPEED_HS;
  h.devEvent(DEVT_CONNECT_DONE);
  step(g);
  CHECK(g.stats.resets == 1 && g.stats.connects == 1 && g.stats.speed == SPEED_HS);
  const FakeHal::Cmd *cfg0 = h.last(CMD_SETEPCONFIG, 0);
  CHECK(cfg0 && (cfg0->p0 & DEPCFG_ACTION_MODIFY) && ((cfg0->p0 >> 3) & 0x7ff) == 64);
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);

  std::string dev = controlIn(h, g, setupBytes(0x80, 6, 0x0100, 0, 64));
  CHECK(dev.size() == 18 && uint8_t(dev[0]) == 18 && uint8_t(dev[1]) == 1 && uint8_t(dev[4]) == 0xef && uint8_t(dev[7]) == 64);
  CHECK(fnv(dev) == 0x12889be8);   // the same device descriptor with and without the network function
  CHECK(uint8_t(dev[8]) == 0x09 && uint8_t(dev[9]) == 0x12 && uint8_t(dev[10]) == 0x01 && uint8_t(dev[11]) == 0x00);

  // SET_ADDRESS: DCFG holds the address before the status stage, the software state after it.
  sendSetup(h, g, setupBytes(0x00, 5, 7, 0, 0));
  CHECK(((h.regs[DCFG] >> 3) & 0x7f) == 7 && g.stats.address == 0);
  h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  CHECK(h.eps[1].active && h.trbType(1) == TRBCTL_CONTROL_STATUS2);
  h.complete(1);
  step(g);
  CHECK(g.stats.address == 7);

  // The data stage carries min(wLength, descriptor) bytes: 9 of 141 here (the T2 log printed the descriptor's length).
  sendSetup(h, g, setupBytes(0x80, 6, 0x0200, 0, 9));
  CHECK(h.eps[1].active && trbResidual(h.trb(1)[2]) == 9 && !(h.trb(1)[3] & TRB_CHN));
  std::string head = h.complete(1);
  step(g);
  h.epEvent(0, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  h.complete(0);
  step(g);
  CHECK(head.size() == 9);
  const unsigned total = uint8_t(head[2]) | uint8_t(head[3]) << 8;
  CHECK(total == 9 + P * 66 + (net ? kNetFunctionBytes : 0));
  sendSetup(h, g, setupBytes(0x80, 6, 0x0302, 0x0409, 2));
  CHECK(h.eps[1].active && trbResidual(h.trb(1)[2]) == 2);
  h.complete(1);
  step(g);
  h.epEvent(0, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  h.complete(0);
  step(g);
  // The full configuration exactly as macOS asks for it (wLength 141: three packets, no zero-length packet).
  std::string config = controlIn(h, g, setupBytes(0x80, 6, 0x0200, 0, uint16_t(total)));
  CHECK(config.size() == total);
  // The same with the status stage's not-ready event ahead of the data stage's completion: still one status, SETUP again.
  sendSetup(h, g, setupBytes(0x80, 6, 0x0200, 0, uint16_t(total)));
  CHECK(h.eps[1].active && trbResidual(h.trb(1)[2]) == total);
  h.trb(1)[2] = 0;
  h.trb(1)[3] &= ~TRB_HWO;
  h.eps[1].active = h.eps[1].running = false;
  h.epEvent(0, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  h.epEvent(1, EPT_XFER_COMPLETE);
  step(g);
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_STATUS3);
  h.complete(0);
  step(g);
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
  // EP0 watchdog: a status stage that never comes; after 1 s the transfer is ended and SETUP armed again.
  sendSetup(h, g, setupBytes(0x80, 6, 0x0100, 0, 18));
  h.complete(1);
  step(g);
  CHECK(!h.eps[0].active && g.stats.ep0Timeouts == 0);
  h.now += 1500000;
  step(g);
  CHECK(g.stats.ep0Timeouts == 1 && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
  config = controlIn(h, g, setupBytes(0x80, 6, 0x0200, 0, 0xffff));
  CHECK(config.size() == total);
  if (!net) CHECK(fnv(config) == goldenConfig(P, true, 2));
  {
    unsigned at = 0, interfaces = 0, endpoints = 0, iads = 0;
    std::vector<unsigned> addresses;
    while (at + 2 <= config.size()) {
      const unsigned len = uint8_t(config[at]), type = uint8_t(config[at + 1]);
      CHECK(len >= 2 && at + len <= config.size());
      if (len < 2) break;
      if (type == 4) ++interfaces;
      if (type == 11) ++iads;
      if (type == 5) {
        ++endpoints;
        addresses.push_back(uint8_t(config[at + 2]));
        const unsigned mps = uint8_t(config[at + 4]) | uint8_t(config[at + 5]) << 8;
        CHECK(uint8_t(config[at + 3]) == 3 ? mps == kNotifyMps : mps == 512);
      }
      at += len;
    }
    // The network function adds an IAD, three interface descriptors (communications; data alternates 0 and 1), three endpoints.
    const unsigned extra = net ? 1 : 0;
    CHECK(at == config.size() && interfaces == 2 * P + 3 * extra && iads == P + extra && endpoints == 3 * P + 3 * extra);
    CHECK(addresses.size() == 3 * P + 3 * extra && addresses[0] == 0x81 && addresses[1] == 0x02 && addresses[2] == 0x82 &&
          addresses[3] == 0x83 && addresses[4] == 0x04 && addresses[5] == 0x84);
    if (P == 3) CHECK(addresses[6] == 0x85 && addresses[7] == 0x06 && addresses[8] == 0x86);
    if (net) CHECK(addresses[3 * P] == 0x87 && addresses[3 * P + 1] == 0x08 && addresses[3 * P + 2] == 0x88);
    // The input port's functions are named "piano input" (string 6).
    if (P == 3) CHECK(uint8_t(config[9 + 2 * 66 + 7]) == 6 && uint8_t(config[9 + 2 * 66 + 8 + 8]) == 6);
  }
  std::string lang = controlIn(h, g, setupBytes(0x80, 6, 0x0300, 0, 255));
  CHECK(lang.size() == 4 && uint8_t(lang[2]) == 0x09 && uint8_t(lang[3]) == 0x04);
  std::string product = controlIn(h, g, setupBytes(0x80, 6, 0x0302, 0x0409, 255));
  CHECK(product.size() == 2 + 2 * std::strlen("piano macOS debug") && product[2] == 'p' && product[3] == 0);
  std::string truncated = controlIn(h, g, setupBytes(0x80, 6, 0x0302, 0x0409, 2));
  CHECK(truncated.size() == 2);
  std::string qualifier = controlIn(h, g, setupBytes(0x80, 6, 0x0600, 0, 10));
  CHECK(qualifier.size() == 10 && uint8_t(qualifier[1]) == 6);
  std::string other = controlIn(h, g, setupBytes(0x80, 6, 0x0700, 0, 0xffff));
  CHECK(other.size() == total && uint8_t(other[1]) == 7);
  if (!net) CHECK(fnv(other) == goldenConfig(P, false, 7));
  if (!net) CHECK(stalls(h, g, setupBytes(0x80, 6, 0x0307, 0x0409, 255)));   // the ACM-only device has no string 7
  if (net) {   // the function's name and the Mac's MAC address (iMACAddress: 12 hex digits, UTF-16)
    const std::string name = controlIn(h, g, setupBytes(0x80, 6, 0x0307, 0x0409, 255));
    CHECK(name.size() == 2 + 2 * std::strlen("piano network") && name[2] == 'p');
    const std::string mac = controlIn(h, g, setupBytes(0x80, 6, 0x0308, 0x0409, 255));
    CHECK(mac.size() == 26 && uint8_t(mac[0]) == 26 && uint8_t(mac[1]) == 3);
    std::string hex;
    for (size_t i = 2; i + 1 < mac.size(); i += 2) { CHECK(mac[i + 1] == 0); hex += mac[i]; }
    for (unsigned i = 0; i < 6; ++i) CHECK(std::stoul(hex.substr(2 * i, 2), nullptr, 16) == kNetHostMac[i]);
    CHECK(std::memcmp(kNetHostMac, kNetDeviceMac, 6) != 0 && (kNetHostMac[0] & 3) == 2 && (kNetDeviceMac[0] & 3) == 2);
  }
  CHECK(stalls(h, g, setupBytes(0x80, 6, 0x0f00, 0, 5)));        // BOS: a USB 2.0 device has none
  CHECK(stalls(h, g, setupBytes(0x80, 6, 0x0309, 0x0409, 255)));  // no string 9
  CHECK(stalls(h, g, setupBytes(0xc0, 0x55, 0, 0, 4)));           // vendor request
  std::string status = controlIn(h, g, setupBytes(0x80, 0, 0, 0, 2));
  CHECK(status.size() == 2 && status[0] == 1);
  std::string cfgv = controlIn(h, g, setupBytes(0x80, 8, 0, 0, 1));
  CHECK(cfgv.size() == 1 && cfgv[0] == 0);

  // SET_CONFIGURATION(1): endpoints configured before the status stage, the OUT transfers queued after it.
  sendSetup(h, g, setupBytes(0x00, 9, 1, 0, 0));
  for (unsigned p = 0; p < P; ++p) {
    const unsigned notify = physOf(notifyEp(p), true), out = physOf(bulkEp(p), false), in = physOf(bulkEp(p), true);
    const FakeHal::Cmd *n = h.last(CMD_SETEPCONFIG, notify), *o = h.last(CMD_SETEPCONFIG, out), *i = h.last(CMD_SETEPCONFIG, in);
    CHECK(n && ((n->p0 >> 1) & 3) == EP_INTERRUPT && ((n->p0 >> 17) & 0x1f) == notifyEp(p) && ((n->p1 >> 25) & 0x1f) == notify);
    CHECK(o && ((o->p0 >> 1) & 3) == EP_BULK && ((o->p0 >> 3) & 0x7ff) == 512 && ((o->p0 >> 17) & 0x1f) == 0 && ((o->p1 >> 25) & 0x1f) == out);
    CHECK(i && ((i->p0 >> 1) & 3) == EP_BULK && ((i->p0 >> 17) & 0x1f) == bulkEp(p) && ((i->p1 >> 25) & 0x1f) == in);
    CHECK(h.regs[DALEPENA] & (1u << notify | 1u << out | 1u << in));
    CHECK(!h.eps[out].active);
  }
  h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  h.complete(1);
  step(g);
  CHECK(g.configured());
  for (unsigned p = 0; p < kPorts; ++p) {
    const unsigned out = physOf(bulkEp(p), false);
    if (p >= P) { CHECK(!h.eps[out].active && !(h.regs[DALEPENA] & 1u << out)); continue; }
    CHECK(h.eps[out].active && h.trbType(out) == TRBCTL_NORMAL && trbResidual(h.trb(out)[2]) == 512u);
  }
  if (net) {   // the network function's notification endpoint (TX FIFO 7); its data interface is at alternate 0: no bulk pair
    const FakeHal::Cmd *n = h.last(CMD_SETEPCONFIG, kNetNotifyPhys);
    CHECK(n && ((n->p0 >> 1) & 3) == EP_INTERRUPT && ((n->p0 >> 17) & 0x1f) == kNetNotifyEp && ((n->p0 >> 3) & 0x7ff) == kNotifyMps);
    CHECK((h.regs[DALEPENA] & 1u << kNetNotifyPhys) && !(h.regs[DALEPENA] & (1u << kNetOutPhys | 1u << kNetInPhys)));
    CHECK(!h.last(CMD_SETEPCONFIG, kNetOutPhys) && !h.eps[kNetOutPhys].active && !h.eps[kNetNotifyPhys].active && !h.linkUp);
  } else {
    for (unsigned phys = kNetNotifyPhys; phys <= kNetInPhys; ++phys) CHECK(!h.last(CMD_SETEPCONFIG, phys) && !(h.regs[DALEPENA] & 1u << phys));
  }

  // CDC-ACM: line coding round trip, then DTR/RTS reaches the hook after the status stage.
  const std::string coding("\x00\x10\x0e\x00\x00\x00\x08", 7);   // 921600 8N1
  controlOut(h, g, setupBytes(0x21, 0x20, 0, 0, 7), coding);
  CHECK(std::memcmp(g.lineCoding[0], coding.data(), 7) == 0);
  std::string got = controlIn(h, g, setupBytes(0xa1, 0x21, 0, 0, 7));
  CHECK(got == coding);
  controlNoData(h, g, setupBytes(0x21, 0x22, 3, 2, 0));   // port 1
  CHECK(h.lines[1] == 3 && h.lines[0] == 0);
  controlNoData(h, g, setupBytes(0x21, 0x22, 3, 0, 0));
  CHECK(h.lines[0] == 3);
  CHECK(stalls(h, g, setupBytes(0x21, 0x22, 3, 2 * P, 0)));   // no such interface
  if (P == 3) {   // the input port: DTR, and a command line arriving on its bulk OUT
    controlNoData(h, g, setupBytes(0x21, 0x22, 1, 4, 0));
    CHECK(h.lines[2] == 1);
    const unsigned out2 = physOf(bulkEp(2), false);
    CHECK(h.eps[out2].active);
    h.complete(out2, "K 0 4\n");
    step(g);
    CHECK(h.rx[2] == "K 0 4\n" && h.eps[out2].active);
  }

  // Bulk IN: a short transfer, then one ending on a packet boundary (chained zero-length packet).
  h.tx[0] = "hello";
  step(g);
  const unsigned in0 = physOf(bulkEp(0), true), out0 = physOf(bulkEp(0), false);
  CHECK(h.eps[in0].active);
  bool zlp = true;
  CHECK(h.complete(in0, std::string(), &zlp) == "hello" && !zlp);
  step(g);
  h.tx[0] = std::string(1024, 'x');
  step(g);
  CHECK(h.complete(in0, std::string(), &zlp) == std::string(1024, 'x') && zlp);
  step(g);
  CHECK(!h.eps[in0].active && g.stats.inBytes == 5 + 1024);
  // Bulk OUT: data reaches the port, the next transfer is queued again; no room, no transfer.
  h.complete(out0, "help\r");
  step(g);
  CHECK(h.rx[0] == "help\r" && h.eps[out0].active);
  h.rxRoom = 100;
  h.complete(out0, "x");
  step(g);
  CHECK(!h.eps[out0].active);
  h.rxRoom = 1u << 20;
  step(g);
  CHECK(h.eps[out0].active);

  // CLEAR_FEATURE(ENDPOINT_HALT) on the bulk IN endpoint.
  controlNoData(h, g, setupBytes(0x02, 1, 0, 0x82, 0));
  CHECK(h.count(CMD_CLEARSTALL, in0) == 1);
  CHECK(stalls(h, g, setupBytes(0x02, 1, 0, 0x8f, 0)));
  if (!net) CHECK(stalls(h, g, setupBytes(0x02, 1, 0, 0x88, 0)));   // no endpoint 8 without the network function

  if (net) netScenario(h, g, P);

  // Bus reset while configured: transfers ended, lines dropped, address and configuration cleared.
  h.tx[0] = "pending";
  step(g);
  CHECK(h.eps[in0].active);
  h.devEvent(DEVT_RESET);
  step(g);
  CHECK(!g.configured() && g.stats.address == 0 && h.lines[0] == 0 && h.lines[1] == 0);
  CHECK(!h.eps[in0].active && !h.eps[out0].active && h.regs[DALEPENA] == 3 && ((h.regs[DCFG] >> 3) & 0x7f) == 0);
  CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
  if (net) CHECK(!h.linkUp && !h.eps[kNetOutPhys].active && !h.eps[kNetInPhys].active && g.netStats.alt == 0);

  // Full speed: 64-byte bulk packets.
  h.regs[DSTS] = (h.regs[DSTS] & ~7u) | SPEED_FS_48;
  h.devEvent(DEVT_CONNECT_DONE);
  step(g);
  CHECK(g.stats.speed == SPEED_FS_48);
  controlNoData(h, g, setupBytes(0x00, 5, 9, 0, 0));
  std::string fs = controlIn(h, g, setupBytes(0x80, 6, 0x0200, 0, 0xffff));
  CHECK(fs.size() == total && uint8_t(fs[9 + 8 + 9 + 5 + 5 + 4 + 5 + 7 + 9 + 4]) == 64);   // first bulk endpoint's wMaxPacketSize
  if (!net) CHECK(fnv(fs) == goldenConfig(P, false, 2));
  sendSetup(h, g, setupBytes(0x00, 9, 1, 0, 0));
  CHECK(((h.last(CMD_SETEPCONFIG, out0)->p0 >> 3) & 0x7ff) == 64);
  h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  h.complete(1);
  step(g);
  CHECK(g.configured());
  if (net) {   // full speed: 64-byte bulk packets for the network function too, 12 Mb/s reported
    CHECK(uint8_t(fs[total - 3]) == 64 && uint8_t(fs[total - 5]) == 0x88);
    controlNoData(h, g, setupBytes(0x01, 0x0b, 1, uint16_t(2 * P + 1), 0));
    CHECK(((h.last(CMD_SETEPCONFIG, kNetInPhys)->p0 >> 3) & 0x7ff) == 64 && h.linkUp && h.linkBps == 12000000);
  }
  // SET_CONFIGURATION before SET_ADDRESS is refused.
  h.devEvent(DEVT_RESET);
  step(g);
  CHECK(stalls(h, g, setupBytes(0x00, 9, 1, 0, 0)));
  // A status stage the host starts in the wrong direction is stalled and SETUP re-armed.
  sendSetup(h, g, setupBytes(0x00, 5, 3, 0, 0));
  const unsigned stallsBefore = g.stats.stalls;
  h.epEvent(0, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step(g);
  CHECK(g.stats.stalls == stallsBefore + 1 && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
  // Not configured and no request for 10 s: one soft disconnect/connect (counters kept), not repeated at once.
  {
    const unsigned setupsBefore = g.stats.setups, startcfg = h.count(CMD_DEPSTARTCFG, 0);
    h.now += 11000000;
    step(g);
    CHECK(g.stats.reconnects == 1 && g.stats.setups == setupsBefore && h.count(CMD_DEPSTARTCFG, 0) == startcfg + 1);
    CHECK((h.regs[DCTL] & DCTL_RUN_STOP) && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP && g.stats.address == 0);
    step(g);
    CHECK(g.stats.reconnects == 1);
    h.devEvent(DEVT_RESET);
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
    controlNoData(h, g, setupBytes(0x00, 5, 4, 0, 0));
    CHECK(g.stats.address == 4);
  }
  // One port only (a core with too few IN endpoints).
  {
    FakeHal h1;
    G g1{};
    g1.bind(&h1, 1, kProduct);
    h1.regs[DSTS] = DSTS_DEVCTRLHLT;
    CHECK(g1.init() && g1.run(1));
    h1.devEvent(DEVT_RESET);
    h1.devEvent(DEVT_CONNECT_DONE);
    step(g1);
    controlNoData(h1, g1, setupBytes(0x00, 5, 1, 0, 0));
    std::string c1 = controlIn(h1, g1, setupBytes(0x80, 6, 0x0200, 0, 0xffff));
    CHECK(c1.size() == 9 + 66 && uint8_t(c1[4]) == 2 && fnv(c1) == goldenConfig(1, true, 2));
  }
  CHECK(g.stats.cmdErrors == 0 && g.stats.cmdTimeouts == 0 && g.stats.startErrors == 0);
  CHECK(g.stats.netInTimeouts == 0);   // a host that reads each NTB in time never meets the NTB IN watchdog
  std::printf("%u ports%s: %u events, %u setups, %u stalls, %llu bytes in, %llu out", P, net ? " + network" : "", g.stats.events,
              g.stats.setups, g.stats.stalls, (unsigned long long)g.stats.inBytes, (unsigned long long)g.stats.outBytes);
  if (net)
    std::printf("; net: %u NTBs (%u frames, %llu bytes) to the host, %u NTBs (%u frames, %llu bytes) from it, %u NTB errors, %u bad "
                "datagrams, %u drops, %u notifications, %u zero-length packets",
                g.netStats.txNtbs, g.netStats.txFrames, (unsigned long long)g.netStats.txBytes, g.netStats.rxNtbs, g.netStats.rxFrames,
                (unsigned long long)g.netStats.rxBytes, g.netStats.ntbErrors, g.netStats.badDatagrams, g.netStats.rxDrops,
                g.netStats.notifications, g.netStats.zlps);
  std::printf("\n");
}

// A system sleep without a host kept (UsbSleep.h quiesce): sleepDisconnect halts the core (RUN_STOP off), ends every transfer and
// forgets the configuration; sleepConnect after the wake runs again with SETUP armed and the counters kept; the host's new
// enumeration configures the device as at the first attach.
static void sleepCycle(bool net, bool quiet)
{
  FakeHal h;
  h.quiet = quiet;
  G g{};
  const unsigned ports = net ? 3 : 2;
  g.bind(&h, ports, kProduct, 0, net);
  h.regs[DSTS] = DSTS_DEVCTRLHLT;
  CHECK(g.init() && g.run(10));
  auto attach = [&](uint16_t address) {
    h.devEvent(DEVT_RESET);
    h.regs[DSTS] = (h.regs[DSTS] & ~7u) | SPEED_HS;
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
    controlNoData(h, g, setupBytes(0x00, 5, address, 0, 0));
    controlNoData(h, g, setupBytes(0x00, 9, 1, 0, 0));
  };
  attach(5);
  CHECK(g.configured() && g.stats.address == 5);
  if (net) {
    controlNoData(h, g, setupBytes(0x01, 0x0b, 1, 2 * ports + 1, 0));
    controlOut(h, g, setupBytes(0x21, ncm::SET_NTB_INPUT_SIZE, 0, 2 * ports, 4), le32(2048));
    CHECK(g.netLinkUp() && h.linkUp && g.netStats.ntbInSize == 2048 && h.eps[kNetOutPhys].active);
  }
  const unsigned resets = g.stats.resets, setups = g.stats.setups;
  bool busy = false;
  for (unsigned phys = 2; phys < kPhys; ++phys) busy = busy || h.eps[phys].active;
  CHECK(busy);   // the ports' bulk transfers queued while configured
  h.tx[0] = std::string(300, 'x');   // console bytes in a bulk IN the host has not taken yet
  g.pump();
  CHECK(g.inBusy(0) && g.takeInUnconfirmed(0) == 300 && g.takeInUnconfirmed(0) == 300);   // in flight: counted while it is
  CompletionIrqRoute line;
  const auto device = +[] {};
  CHECK(line.bind(device) && line.arm(device, true) && line.select() == device);
  CHECK(!line.quiesce(device) && (h.regs[DCTL] & DCTL_RUN_STOP));
  line.complete();
  CHECK(line.quiesce(device) && g.sleepDisconnect() && !line.armed);
  CHECK(g.takeInUnconfirmed(0) == 300 && g.takeInUnconfirmed(0) == 0);   // ended unfinished by the disconnect: counted once
  CHECK(!(h.regs[DCTL] & DCTL_RUN_STOP) && (h.regs[DSTS] & DSTS_DEVCTRLHLT));
  CHECK(!g.configured() && g.stats.address == 0 && ((h.regs[DCFG] >> 3) & 0x7f) == 0);
  CHECK(!g.netLinkUp() && !h.linkUp && g.netStats.alt == 0 && g.netStats.ntbInSize == ncm::kNtbMax);
  for (unsigned phys = 1; phys < kPhys; ++phys) CHECK(!h.eps[phys].active);
  CHECK(!(h.trb(0)[3] & TRB_HWO));   // EP0's SETUP was armed up to the halt; the core's soft reset ends it
  g.pump();   // nothing queued while disconnected
  for (unsigned phys = 1; phys < kPhys; ++phys) CHECK(!h.eps[phys].active);
  // Events queued before the halt must be acknowledged without rearming the old EP0.
  h.devEvent(DEVT_RESET);
  h.devEvent(DEVT_DISCONNECT);
  const unsigned startcfg = h.count(CMD_DEPSTARTCFG, 0);
  const unsigned setupStarts = h.count(CMD_STARTTRANSFER, 0);
  CHECK(line.quiesce(device) && g.sleepConnect() && !line.armed);
  CHECK(line.arm(device, true));
  CHECK(h.regs[GEVNTCOUNT] == 0 && h.count(CMD_STARTTRANSFER, 0) == setupStarts + 1);
  CHECK((h.regs[DCTL] & DCTL_RUN_STOP) && !(h.regs[DSTS] & DSTS_DEVCTRLHLT));
  CHECK(h.count(CMD_DEPSTARTCFG, 0) == startcfg + 1 && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
  CHECK(g.stats.resets == resets && g.stats.setups == setups);   // the counters kept across the sleep
  attach(6);
  CHECK(g.configured() && g.stats.address == 6 && g.stats.resets == resets + 1);
  if (net) {
    CHECK(!g.netLinkUp() && !h.eps[kNetOutPhys].active);
    controlNoData(h, g, setupBytes(0x01, 0x0b, 1, 2 * ports + 1, 0));
    CHECK(g.netLinkUp() && h.linkUp && h.eps[kNetOutPhys].active);
  }
  CHECK(g.stats.cmdErrors == 0 && g.stats.cmdTimeouts == 0 && g.stats.startErrors == 0);
  std::printf("sleep cycle%s: disconnected, connected again, enumerated afresh\n", net ? " with network" : "");
}

// EP0 left the controller's way and the controller recovery (USB-WEDGE.md), against the FakeHal's model of the core's control state
// machine (fsm): energy-e4's stale requests after a kept sleep, chg-fix1's lost SET_ADDRESS at a bus reset, a SETUP_PENDING data stage,
// a bus reset in the middle of a transfer, a command that never completes (the recovery), a silent wedge.
static unsigned countAfter(const FakeHal &h, size_t from, uint32_t command, unsigned phys)
{
  unsigned n = 0;
  for (size_t i = from; i < h.cmds.size(); ++i) n += h.cmds[i].command == command && h.cmds[i].phys == phys;
  return n;
}

static void wedgeScenarios(bool quiet)
{
  auto boot = [&](FakeHal &h, G &g, bool net) {
    h.quiet = quiet;
    h.fsm = true;
    g.bind(&h, 3, kProduct, 1000, net);
    h.regs[DSTS] = DSTS_DEVCTRLHLT;
    uint32_t w = 0;
    CHECK(g.softReset(true, &w) && g.init() && g.run(10));
  };
  auto enumerate = [&](FakeHal &h, G &g, uint16_t address) {
    h.hostReset();
    h.regs[DSTS] = (h.regs[DSTS] & ~7u) | SPEED_HS;
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
    controlNoData(h, g, setupBytes(0x00, 5, address, 0, 0));
    controlNoData(h, g, setupBytes(0x00, 9, 1, 0, 0));
    controlNoData(h, g, setupBytes(0x21, 0x22, 3, 0, 0));   // the console's DTR
    CHECK(g.configured() && g.stats.address == address && h.lines[0] == 3 && !h.owes);
  };
  // energy-e4, wake 2: a 2-stage request the host sent while the system was frozen is answered after the thaw; the host gave up on it
  // long ago and never runs its status stage. The watchdog leaves it with SET STALL (the core back in its SETUP phase), so the next
  // request (the console's DTR drop at 11:25:36) lands; no command times out, bulk OUT keeps going.
  {
    FakeHal h;
    G g{};
    boot(h, g, true);
    enumerate(h, g, 5);
    const unsigned out0 = physOf(bulkEp(0), false);
    CHECK(h.eps[out0].active);
    CHECK(h.hostSetup(setupBytes(0x21, 0x22, 3, 4, 0)));   // the stale port-2 open
    step(g);
    CHECK(h.owes && !h.eps[1].active && g.stats.ep0Timeouts == 0);
    const size_t mark = h.cmds.size();
    h.now += 1500000;
    step(g);
    CHECK(g.stats.ep0Timeouts == 1 && countAfter(h, mark, CMD_SETSTALL, 0) == 1 && !h.owes);
    CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP && !g.wedged());
    CHECK(h.hostSetup(setupBytes(0x21, 0x22, 0, 0, 0)));   // the console closed: handed out at once
    step(g);
    h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    step(g);
    CHECK(h.eps[1].active && h.trbType(1) == TRBCTL_CONTROL_STATUS2);
    h.complete(1);
    step(g);
    CHECK(h.lines[0] == 0 && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
    h.complete(out0, "x");
    step(g);
    CHECK(h.rx[0] == "x" && h.eps[out0].active);
    CHECK(g.stats.cmdTimeouts == 0 && h.stuckCmds == 0 && !g.wedged());
  }
  // energy-e4, wake 1: a SET_LINE_CODING whose data stage never comes: its OUT TRB ended, EP0 stalled, SETUP again; the next request works.
  {
    FakeHal h;
    G g{};
    boot(h, g, false);
    enumerate(h, g, 6);
    CHECK(h.hostSetup(setupBytes(0x21, 0x20, 0, 4, 7)));
    step(g);
    CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_DATA);
    const size_t mark = h.cmds.size();
    h.now += 1500000;
    step(g);
    CHECK(countAfter(h, mark, CMD_ENDTRANSFER, 0) == 1 && countAfter(h, mark, CMD_SETSTALL, 0) == 1 && !h.owes);
    controlNoData(h, g, setupBytes(0x21, 0x22, 1, 4, 0));
    CHECK(h.lines[2] == 1 && g.stats.cmdTimeouts == 0);
  }
  // A SETUP during an IN data stage: the core ends the data TRB with SETUP_PENDING and holds the SETUP until the status stage is done
  // (the reference's ep0.c note); the gadget stalls and restarts at the status not-ready event, the held SETUP is handed out.
  {
    FakeHal h;
    G g{};
    boot(h, g, false);
    enumerate(h, g, 7);
    CHECK(h.hostSetup(setupBytes(0x80, 6, 0x0100, 0, 18)));
    step(g);
    CHECK(h.eps[1].active && h.trbType(1) == TRBCTL_CONTROL_DATA);
    uint32_t *t = h.trb(1);
    t[2] = (TRBSTS_SETUP_PENDING << 28) | trbResidual(t[2]);
    t[3] &= ~TRB_HWO;
    h.eps[1].active = h.eps[1].running = false;
    h.epEvent(1, EPT_XFER_COMPLETE);
    h.held = setupBytes(0x21, 0x22, 0, 0, 0);
    h.epEvent(0, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    const unsigned linesBefore = h.lines[0], setupsBefore = g.stats.setups;
    step(g);
    CHECK(linesBefore == 3 && h.held.empty() && g.stats.setups == setupsBefore + 1);   // handed out after the stall, and parsed
    h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    step(g);
    CHECK(h.eps[1].active && h.trbType(1) == TRBCTL_CONTROL_STATUS2);
    h.complete(1);
    step(g);
    CHECK(h.lines[0] == 0 && g.stats.cmdTimeouts == 0);
  }
  // chg-fix1: the host's SET_ADDRESS lands in the armed SETUP TRB in the same batch as the bus reset. The armed TRB is kept, so the
  // SETUP is not lost (ending and re-arming it made the completion look stale and left the core owing the status stage).
  {
    FakeHal h;
    G g{};
    boot(h, g, false);
    h.hostReset();
    h.regs[DSTS] = (h.regs[DSTS] & ~7u) | SPEED_HS;
    h.devEvent(DEVT_CONNECT_DONE);
    CHECK(h.hostSetup(setupBytes(0x00, 5, 9, 0, 0)));
    step(g);
    CHECK(((h.regs[DCFG] >> 3) & 0x7f) == 9 && g.stats.stale == 0);
    h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    step(g);
    h.complete(1);
    step(g);
    CHECK(g.stats.address == 9 && !h.owes);
    // The dead end itself (a SETUP the software never saw, the core waiting for its status): SET STALL, the armed TRB stays, the
    // host's retry lands.
    h.owes = true;
    const size_t mark = h.cmds.size();
    h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    step(g);
    CHECK(g.stats.ep0Resyncs == 1 && countAfter(h, mark, CMD_SETSTALL, 0) == 1 && countAfter(h, mark, CMD_STARTTRANSFER, 0) == 0);
    CHECK(!h.owes && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
    controlNoData(h, g, setupBytes(0x00, 9, 1, 0, 0));
    CHECK(g.configured());
    // A not-ready with the transfer-active bit (the normal data-stage case) is no resync.
    h.epEvent(1, EPT_XFER_NOT_READY, 8 | EP0_NOTREADY_DATA);
    step(g);
    CHECK(g.stats.ep0Resyncs == 1);
  }
  // A bus reset in the middle of a transfer: EP0 stalled and SETUP armed before any other END TRANSFER (a held SETUP would block them).
  {
    FakeHal h;
    G g{};
    boot(h, g, true);
    enumerate(h, g, 3);
    CHECK(h.hostSetup(setupBytes(0x21, 0x22, 1, 4, 0)));
    step(g);
    CHECK(h.owes);
    const size_t mark = h.cmds.size();
    h.devEvent(DEVT_RESET);   // the core: a reset in the status stage (no held SETUP)
    step(g);
    size_t stall = 0, firstBulkEnd = 0;
    for (size_t i = mark; i < h.cmds.size(); ++i) {
      if (!stall && h.cmds[i].command == CMD_SETSTALL && h.cmds[i].phys == 0) stall = i;
      if (!firstBulkEnd && h.cmds[i].command == CMD_ENDTRANSFER && h.cmds[i].phys >= 2) firstBulkEnd = i;
    }
    CHECK(stall && firstBulkEnd && stall < firstBulkEnd);
    CHECK(h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP && !g.configured() && g.stats.cmdTimeouts == 0);
    h.owes = false;
    enumerate(h, g, 4);
  }
  // A command that never completes (energy-e4 after the replug: END TRANSFER with a SETUP held): the gadget is wedged, issues nothing
  // on top, and recover() (RUN_STOP off, DCTL.CSFTRST, the device side again, RUN_STOP on) brings a fresh enumeration; counters kept.
  {
    FakeHal h;
    G g{};
    boot(h, g, true);
    enumerate(h, g, 5);
    controlNoData(h, g, setupBytes(0x01, 0x0b, 1, 7, 0));   // the NCM data interface's alternate 1: the link up
    CHECK(h.linkUp);
    CHECK(h.hostSetup(setupBytes(0x21, 0x22, 3, 4, 0)));
    step(g);
    h.held = setupBytes(0x21, 0x22, 0, 0, 0);   // the host's next request, held: the core owes the status stage
    h.hostReset();                               // as old code would: END TRANSFER with the SETUP held
    h.held = setupBytes(0x21, 0x22, 0, 0, 0);
    h.owes = true;
    const unsigned out0 = physOf(bulkEp(0), false);
    CHECK(h.eps[out0].active);
    step(g);
    CHECK(g.stats.cmdTimeouts == 0);   // the new order: EP0 first (the stall hands the held SETUP out), then the ENDs go through
    CHECK(!g.wedged() && h.stuckCmds == 0);
    // Now a command that is stuck for a reason we do not know: wedged at its timeout, nothing more issued.
    enumerate(h, g, 6);
    controlNoData(h, g, setupBytes(0x01, 0x0b, 1, 7, 0));
    CHECK(h.linkUp);
    h.stuck = true;
    h.tx[0] = "after";
    const size_t mark = h.cmds.size();
    step(g);
    CHECK(g.wedged() && g.stats.cmdTimeouts == 1 && g.stats.wedges == 1);
    const size_t wedgedAt = h.cmds.size();
    CHECK(wedgedAt == mark + 1);
    h.tx[0] = "more";
    h.tx[1] = "still queued";
    h.now += 1500000;
    step(g);
    step(g);
    CHECK(g.inBusy(0) && h.cmds.size() == wedgedAt && h.tx[0] == "more" && h.tx[1] == "still queued");
    const unsigned resets = g.stats.resets, setups = g.stats.setups, links = h.linkEvents;
    uint32_t waited = 0;
    CHECK(g.recover(true, &waited));
    CHECK(h.softResets == 2 && !h.stuck && !g.wedged() && g.stats.recoveries == 1 && g.stats.wedges == 1);
    CHECK(g.stats.resets == resets && g.stats.setups == setups && !g.configured() && h.lines[0] == 0);
    CHECK(!h.linkUp && h.linkEvents == links + 1);   // the link went down with the recovery
    CHECK((h.regs[DCTL] & DCTL_RUN_STOP) && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP);
    enumerate(h, g, 7);
    CHECK(g.stats.resets == resets + 1);
  }
  // A reset alone does not restore the link. Both restart stages can fail, then succeed on the next attempt.
  {
    FakeHal h;
    G g{};
    boot(h, g, false);
    enumerate(h, g, 9);
    h.timeoutNextStartPhys = 0;
    const size_t mark = h.cmds.size();
    sendSetup(h, g, setupBytes(0x21, 0x20, 0, 0, 7));   // SET_LINE_CODING, OUT data
    CHECK(g.wedged() && h.cmds.size() == mark + 1 && !g.stats.cmdSkipped);
    CHECK((h.trb(0)[3] & TRB_HWO) && h.trbType(0) == TRBCTL_CONTROL_DATA);
    uint32_t waited = 0;
    h.rejectStartCfg = true;
    CHECK(!g.recover(true, &waited) && g.wedged() && !g.stats.recoveries && g.stats.cmdErrors == 1);
    h.rejectStartCfg = false;
    h.holdHalt = true;
    CHECK(!g.recover(true, &waited) && g.wedged() && !g.stats.recoveries);
    h.holdHalt = false;
    CHECK(g.recover(true, &waited) && !g.wedged() && g.stats.recoveries == 1);
    enumerate(h, g, 10);
  }
  // A rejected START has no resource. The previous bulk IN resource must never be ended a second time.
  {
    FakeHal h;
    G g{};
    boot(h, g, false);
    enumerate(h, g, 11);
    const unsigned in = physOf(bulkEp(0), true);
    h.tx[0] = "ok";
    step(g);
    CHECK(h.eps[in].active && h.complete(in) == "ok");
    step(g);
    const size_t mark = h.cmds.size();
    h.rejectNextStartPhys = in;
    h.tx[0] = "lost";
    step(g);
    CHECK(!g.wedged() && !g.inBusy(0) && !countAfter(h, mark, CMD_ENDTRANSFER, in));
    CHECK(g.stats.startErrors == 1 && g.takeInUnconfirmed(0) == 4 && !g.takeInUnconfirmed(0));
    h.tx[0] = "next";
    step(g);
    CHECK(h.eps[in].active && h.complete(in) == "next");
  }
  // A silent wedge: four EP0 recoveries with no control transfer completed in between mark the gadget wedged.
  {
    FakeHal h;
    G g{};
    boot(h, g, false);
    enumerate(h, g, 8);
    for (unsigned i = 0; i < 4; ++i) {
      CHECK(!g.wedged());
      CHECK(h.hostSetup(setupBytes(0x21, 0x22, 3, 4, 0)));
      step(g);
      h.now += 1500000;
      step(g);
    }
    CHECK(g.wedged() && g.stats.ep0Timeouts == 4 && g.stats.cmdTimeouts == 0);
    uint32_t waited = 0;
    CHECK(g.recover(true, &waited) && !g.wedged());
    enumerate(h, g, 9);
  }
  // traceMore: a fresh budget after a wake, within the configured limit; SETUP notes again.
  {
    FakeHal h;
    G g{};
    h.quiet = quiet;
    g.bind(&h, 2, kProduct, 0, false);
    g.traceMore(32, 16);   // no trace configured: stays off
    h.regs[DSTS] = DSTS_DEVCTRLHLT;
    CHECK(g.init() && g.run(10));
  }
  std::printf("EP0 and the controller recovery: the e4 replay, a stale data stage, SETUP_PENDING, chg-fix1's lost SET_ADDRESS, a reset "
              "mid-transfer, a stuck command recovered by the soft reset, a silent wedge\n");
}

static void attachComposite(FakeHal &h, G &g)
{
  h.hostReset();
  h.devEvent(DEVT_CONNECT_DONE);
  step(g);
  controlNoData(h, g, setupBytes(0, 5, 7, 0, 0));
  controlNoData(h, g, setupBytes(0, 9, 1, 0, 0));
  controlNoData(h, g, setupBytes(1, 11, 1, 2 * kPorts + 1, 0));
  CHECK(g.configured() && h.linkUp && g.netLinkUp());
}

static void busSuspend(unsigned state)
{
  FakeHal h;
  G g{};
  g.bind(&h, kPorts, kProduct, 0, true);
  CHECK(g.init() && g.run(10));
  attachComposite(h, g);
  const unsigned shellIn = physOf(bulkEp(kPortPipe), true), hidIn = physOf(bulkEp(kPortInput), true);
  h.netTx.push_back(bytes(484, 50));
  step(g);
  CHECK(h.eps[kNetInPhys].active && (h.trb(kNetInPhys, 1)[3] & TRB_HWO));
  sendSetup(h, g, setupBytes(0x80, 8, 0, 0, 1));
  CHECK(g.ep0Active() && h.eps[1].active);
  const auto commands = h.cmds.size();
  const auto links = h.linkEvents;
  CHECK(h.rd(DEVTEN) & DEVTEN_WAKEUP);
  h.tx[kPortPipe] = "shell";
  h.tx[kPortInput] = "hid";
  h.netTx.push_back(bytes(80, 51));
  h.regs[DSTS] = state << 18;
  h.devEvent(DEVT_LINK_CHANGE, state);
  h.complete(kNetOutPhys, hostNtb({bytes(64, 52)}, 0));
  for (unsigned i = 0; i < 3; ++i) {
    h.now += 5000000;
    step(g);
  }
  CHECK(h.cmds.size() == commands && g.ep0Active() && h.eps[1].active && !g.stats.ep0Timeouts);
  CHECK(h.eps[kNetInPhys].active && (h.trb(kNetInPhys, 1)[3] & TRB_HWO));
  CHECK(h.eps[kNetOutPhys].active && !h.eps[shellIn].active && !h.eps[hidIn].active);
  CHECK(h.netRx == std::vector<std::string>{bytes(64, 52)} && h.netTx.size() == 1);
  CHECK(h.linkEvents == links && g.configured() && g.netLinkUp());

  // A live link sample resumes the work even with no link event pending.
  h.now += 3000000;
  h.regs[DSTS] = SPEED_HS;
  step(g);
  CHECK(h.eps[kNetOutPhys].active && h.eps[shellIn].active && h.eps[hidIn].active);
  CHECK(h.complete(shellIn) == "shell" && h.complete(hidIn) == "hid");
  const auto first = h.complete(kNetInPhys);
  step(g);
  const auto second = h.complete(kNetInPhys);
  step(g);
  std::vector<std::string> frames;
  unsigned sequence = 99;
  CHECK(deviceNtb(first, frames, &sequence) && sequence == 0 && frames == std::vector<std::string>{bytes(484, 50)});
  frames.clear();
  CHECK(deviceNtb(second, frames, &sequence) && sequence == 1 && frames == std::vector<std::string>{bytes(80, 51)});
  h.now += 1000000;
  step(g);
  CHECK(g.ep0Active() && !g.stats.ep0Timeouts && h.linkEvents == links);
  ++h.now;
  step(g);
  CHECK(!g.ep0Active() && g.stats.ep0Timeouts == 1 && h.trbType(0) == TRBCTL_CONTROL_SETUP);
  CHECK(controlIn(h, g, setupBytes(0x80, 8, 0, 0, 1)) == std::string(1, '\1'));
}

static void eventRingRecovery(unsigned invalidCount, bool loanFirst = false)
{
  FakeHal h;
  G g{};
  g.bind(&h, kPorts, kProduct, 0, true);
  CHECK(g.init() && g.run(10));
  CHECK(h.rd(DEVTEN) & DEVTEN_OVERFLOW);
  attachComposite(h, g);
  const auto commands = h.cmds.size();
  const auto connects = g.stats.connects;
  h.devEvent(DEVT_CONNECT_DONE);   // the unsynchronized ring must not reconfigure EP0
  if (invalidCount) h.regs[GEVNTCOUNT] = invalidCount;
  else h.devEvent(DEVT_OVERFLOW);   // the marker can follow a completion it makes invalid
  if (loanFirst) CHECK(!g.quiesceForHandoff());
  else step(g);
  CHECK(g.wedged() && g.stats.wedges == 1 && g.stats.overflows == unsigned(!invalidCount));
  CHECK(h.rd(GEVNTCOUNT) == (invalidCount & 3) && h.cmds.size() == commands && g.stats.connects == connects);
  CHECK(!g.quiesceForHandoff() && h.cmds.size() == commands);
  uint32_t waited = 0;
  CHECK(g.recover(true, &waited) && !g.wedged() && g.stats.recoveries == 1 && h.softResets == 1);
  CHECK(!h.rd(GEVNTCOUNT) && g.stats.wedges == 1 && g.stats.overflows == unsigned(!invalidCount));
  for (unsigned phys = 1; phys < kPhys; ++phys) CHECK(!h.eps[phys].active);
  attachComposite(h, g);
  CHECK(h.eps[kNetOutPhys].active && !g.stats.stale);
}

static void permanentEventFault()
{
  FakeHal h;
  G g{};
  UsbRecovery recovery;
  g.bind(&h, kPorts, kProduct, 0, true);
  CHECK(g.init() && g.run(10));
  attachComposite(h, g);
  h.regs[GEVNTCOUNT] = Layout::kEventBytes + 4;
  h.stuckEventCount = h.stuckSoftReset = true;
  const auto commands = h.cmds.size();
  CHECK(g.poll() == 0 && g.wedged());
  g.abandonSession();
  CHECK(!g.configured() && !g.netLinkUp() && !h.linkUp);
  uint32_t waited = 0;
  for (unsigned pass = 0; pass < 64; ++pass) {
    CHECK(g.poll() == 0);   // the persistent register must never cause a busy pass
    if (const uint32_t ms = recovery.waitMs(h.now / 1000, true)) h.udelay(ms * 1000);
    else {
      const bool ok = g.recover(true, &waited);
      CHECK(!ok && waited == 200000);
      recovery.attempted(h.now / 1000, ok);
    }
  }
  CHECK(h.softResets == 1 && recovery.attempts() == UsbRecovery::kTries && recovery.exhausted() && h.cmds.size() == commands);
  CHECK(g.wedged() && !g.sleepDisconnect());
  recovery.clear();   // the sleep park discards the prior session's backoff and budget
  CHECK(!g.sleepConnect() && !recovery.waitMs(h.now / 1000, true));
  h.stuckEventCount = h.stuckSoftReset = false;
  CHECK(g.recover(true, &waited) && !g.wedged());
  attachComposite(h, g);
}

static void pauseRecoveryForSleep(unsigned pauseAt)
{
  FakeHal h;
  G g{};
  g.bind(&h, kPorts, kProduct, 0, true);
  CHECK(g.init() && g.run(10));
  attachComposite(h, g);
  h.devEvent(DEVT_OVERFLOW);
  CHECK(!g.poll() && g.wedged());
  CompletionIrqRoute line;
  const auto device = +[] {};
  CHECK(line.bind(device) && line.arm(device, true) && line.select() == device);
  CHECK(!line.quiesce(device) && !h.softResets);
  line.complete();
  CHECK(line.quiesce(device));
  unsigned checkpoints = 0;
  uint32_t waited = 0;
  CHECK(!g.recover(true, &waited, [&] { CHECK(!line.armed && !line.inFlight); return ++checkpoints == pauseAt; }));
  CHECK(checkpoints == pauseAt && h.softResets == unsigned(pauseAt > 1));
  CHECK(g.wedged() && !h.linkUp && !(h.rd(DCTL) & DCTL_RUN_STOP));
  CHECK(!g.sleepDisconnect() && !g.sleepConnect());
  CHECK(g.recover(true, &waited) && !g.wedged());
  CHECK(line.arm(device, true));
  attachComposite(h, g);
}

static void ncmStartFailure(unsigned rejections, bool timeout)
{
  FakeHal h;
  G g{};
  g.bind(&h, kPorts, kProduct, 0, true);
  CHECK(g.init() && g.run(10));
  attachComposite(h, g);
  if (timeout) h.timeoutNextStartPhys = kNetInPhys;
  else {
    h.rejectNextStartPhys = kNetInPhys;
    h.rejectStartCount = rejections;
  }
  h.netTx.push_back(bytes(484, 54));
  step(g);
  const bool sent = !timeout && rejections == 1;
  CHECK(h.count(CMD_STARTTRANSFER, kNetInPhys) == (timeout ? 1u : 2u));
  CHECK(g.stats.startErrors == rejections && g.stats.cmdTimeouts == unsigned(timeout));
  CHECK(h.netTx.empty() && h.eps[kNetInPhys].active == sent && g.wedged() == timeout);
  CHECK(g.netStats.txNtbs == unsigned(sent) && g.netStats.txFrames == unsigned(sent) && g.netStats.zlps == unsigned(sent));
  CHECK(g.netStats.txStartDrops == unsigned(!sent) && g.netStats.txBytes == (sent ? 484u : 0u));
  CHECK(h.count(CMD_ENDTRANSFER, kNetInPhys) == 0);
  if (timeout) {
    uint32_t waited = 0;
    CHECK(g.recover(true, &waited) && !g.wedged());
    attachComposite(h, g);
  }
  unsigned sequence = 99;
  std::vector<std::string> frames;
  if (sent) {
    bool zlp = false;
    const auto block = h.complete(kNetInPhys, {}, &zlp);
    CHECK(zlp && deviceNtb(block, frames, &sequence) && sequence == 0 && frames == std::vector<std::string>{bytes(484, 54)});
    frames.clear();
  }
  h.netTx.push_back(bytes(80, 55));
  step(g);
  CHECK(h.eps[kNetInPhys].active);
  const auto block = h.complete(kNetInPhys);
  CHECK(deviceNtb(block, frames, &sequence) && sequence == unsigned(sent) && frames == std::vector<std::string>{bytes(80, 55)});
  step(g);
  CHECK(!h.eps[kNetInPhys].active);
}

// The core outside the device role (C6: the host role at the takeover): every entry that would touch a device register refuses, and
// none is touched (no endpoint command, DCTL and DCFG as they were, the role left alone).
static void hostRoleRefused()
{
  for (uint32_t gctl : {0x00101005u, 0x00103005u, 0x00100005u}) {
    FakeHal h;
    h.regs[GCTL] = gctl;
    h.regs[DCTL] = 0x10f00000;
    h.regs[DCFG] = 0x0048080c;
    h.regs[DALEPENA] = 0;
    G g{};
    g.bind(&h, 3, 0x0001);
    uint32_t waited = 7;
    CHECK(!g.halt(10) && !g.softReset(true, &waited) && waited == 0 && !g.init() && !g.initDevice() && !g.run(10));
    CHECK(!g.sleepDisconnect() && !g.sleepConnect() && h.regs[DALEPENA] == 0);
    CHECK(h.cmds.empty() && h.regs[DCTL] == 0x10f00000 && h.regs[DCFG] == 0x0048080c && h.regs[GCTL] == gctl);
  }
}

// The per-unit identity (UsbDescriptors.h UnitIdentity, docs/drivers/usb-device-debug.md multi-unit section): the derivation
// table for the two pads against its documented values, the escape over the whole reserved fixed-MAC set kFixedMacs (the shared
// contract with tooling/native/piano-usbnet-address/piano-usbnet-address.sh and tooling/native/desk-ssh.sh), the ADT property's
// parser, and an enumerated core serving string 3, string 8 and GET_NET_ADDRESS from it — then the missing property's legacy
// fallback, byte for byte.
static std::string utf16Of(const char *s)
{
  std::string r;
  for (; *s; ++s) { r.push_back(*s); r.push_back('\0'); }
  return r;
}
static void sameMacs(const UnitIdentity &u, const char *device, const char *host, const char *hostHex)
{
  CHECK(!std::memcmp(u.netDeviceMac, device, 6) && !std::memcmp(u.netHostMac, host, 6));
  CHECK(!std::memcmp(u.netMacHex, hostHex, 13));   // iMACAddress: the Mac's end as 12 uppercase hex digits, NUL-ended
}
static void unitIdentityTests(bool quiet)
{
  (void)quiet;
  const uint8_t nullEthernet[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
  UnitIdentity u;
  const uint8_t pad1[4] = {0x0a, 0x0b, 0x00, 0xc3}, pad2[4] = {0x0c, 0x0d, 0x00, 0x93};
  deriveUnitIdentity(pad1, u);   // pad1
  CHECK(!std::strcmp(u.serial, "PIANO0A0B00C3"));
  sameMacs(u, "\x02\x50\x49\x41\x00\xc2", "\x02\x50\x49\x41\x00\xc3", "0250494100C3");
  deriveUnitIdentity(pad2, u);   // pad2
  CHECK(!std::strcmp(u.serial, "PIANO0C0D0093"));
  sameMacs(u, "\x02\x50\x49\x41\x00\x92", "\x02\x50\x49\x41\x00\x93", "025049410093");
  // Zero collision with the legacy set (4e:01 en0's shared address, 4e:02, 4e:03), both ends locally administered unicast.
  const UnitIdentity p1 = [] { UnitIdentity v; const uint8_t s[4] = {0x0a, 0x0b, 0x00, 0xc3}; deriveUnitIdentity(s, v); return v; }();
  const UnitIdentity p2 = [] { UnitIdentity v; const uint8_t s[4] = {0x0c, 0x0d, 0x00, 0x93}; deriveUnitIdentity(s, v); return v; }();
  CHECK(std::memcmp(p1.netDeviceMac, kNetDeviceMac, 6) && std::memcmp(p1.netDeviceMac, kNetHostMac, 6) &&
        std::memcmp(p1.netHostMac, kNetDeviceMac, 6) && std::memcmp(p1.netHostMac, kNetHostMac, 6) &&
        std::memcmp(p1.netHostMac, nullEthernet, 6) && std::memcmp(p1.netDeviceMac, nullEthernet, 6) &&
        std::memcmp(p1.netDeviceMac, p2.netDeviceMac, 6) && std::memcmp(p1.netHostMac, p2.netHostMac, 6) &&
        std::memcmp(p2.netDeviceMac, kNetDeviceMac, 6) && std::memcmp(p2.netHostMac, kNetHostMac, 6) &&
        std::memcmp(p2.netDeviceMac, nullEthernet, 6) && std::memcmp(p2.netHostMac, nullEthernet, 6));
  CHECK((p1.netHostMac[0] & 3) == 2 && (p1.netDeviceMac[0] & 3) == 2 && (p2.netHostMac[0] & 3) == 2);
  // The escape: a serial whose pair would come out as a fixed identity flips b2's top bit instead. The reserved set kFixedMacs
  // (4e:01 en0's shared address, 4e:02/4e:03 the legacy USB pair, 4e:04 the Wi-Fi station) is the one shared contract also
  // stated by tooling/native/piano-usbnet-address/piano-usbnet-address.sh and tooling/native/desk-ssh.sh.
  const uint8_t escape1[4] = {0x00, 0x00, 0x4e, 0x02}, escape2[4] = {0xde, 0xad, 0x4e, 0x03},
              wifi04[4] = {0x00, 0x00, 0x4e, 0x04}, wifi01[4] = {0x00, 0x00, 0x4e, 0x01}, b3zero[4] = {0x00, 0x00, 0x4e, 0x00};
  deriveUnitIdentity(escape1, u);
  CHECK(!std::strcmp(u.serial, "PIANO00004E02") && u.netDeviceMac[4] == 0xce && u.netHostMac[4] == 0xce);
  CHECK(std::memcmp(u.netDeviceMac, kNetDeviceMac, 6) && std::memcmp(u.netHostMac, kNetHostMac, 6));
  deriveUnitIdentity(escape2, u);
  CHECK(u.netDeviceMac[4] == 0xce && u.netDeviceMac[5] == 0x02 && u.netHostMac[5] == 0x03);
  deriveUnitIdentity(wifi04, u);   // 4e04: the tablet's end would be the Wi-Fi station's fixed 4e:04 -> escaped too (finding 15)
  CHECK(u.netDeviceMac[4] == 0xce && u.netDeviceMac[5] == 0x04 && u.netHostMac[4] == 0xce && u.netHostMac[5] == 0x05);
  deriveUnitIdentity(wifi01, u);   // 4e01: the Mac's end would be en0's shared 4e:01 -> escaped too
  CHECK(u.netDeviceMac[4] == 0xce && u.netDeviceMac[5] == 0x00 && u.netHostMac[4] == 0xce && u.netHostMac[5] == 0x01);
  deriveUnitIdentity(b3zero, u);   // 4e00 escapes with it (same Mac end 4e:01)
  CHECK(u.netDeviceMac[4] == 0xce && u.netHostMac[4] == 0xce);
  // The reservation, exhaustively: for every b3 a b2 = 0x4e serial derives, neither end equals any fixed MAC; the escape flips
  // b2's top bit exactly when b3 & 0xfe is 0x00 (Mac end 4e:01), 0x02 (legacy pair) or 0x04 (tablet end 4e:04); every other
  // pair keeps b2 = 4e with byte-identical low bits (the invariant serials' mapping is untouched).
  bool escSeen[3] = {};
  for (unsigned b3 = 0; b3 <= 0xff; ++b3) {
    const uint8_t s4e[4] = {0x00, 0x00, 0x4e, uint8_t(b3)};
    deriveUnitIdentity(s4e, u);
    bool hitsFixed = false;
    for (unsigned f = 0; f < 4 && !hitsFixed; ++f)
      hitsFixed = !std::memcmp(u.netDeviceMac, kFixedMacs[f], 6) || !std::memcmp(u.netHostMac, kFixedMacs[f], 6);
    CHECK(!hitsFixed);
    const uint8_t pair = uint8_t(b3 & 0xfe);
    const bool esc = pair == 0x00 || pair == 0x02 || pair == 0x04;
    CHECK(u.netDeviceMac[4] == (esc ? 0xce : 0x4e) && u.netHostMac[4] == (esc ? 0xce : 0x4e) &&
          u.netDeviceMac[5] == uint8_t(b3 & 0xfe) && u.netHostMac[5] == uint8_t(b3 | 0x01));
    if (esc) escSeen[pair / 2] = true;
  }
  CHECK(escSeen[0] && escSeen[1] && escSeen[2]);   // all three reserved pairs exercised

  // An enumerated core serves the identity: string 3 (bLength 28: 2 + 2 x 13, UTF-16LE), string 8, GET_NET_ADDRESS.
  auto enumerate = [](FakeHal &h, G &g) {
    h.hostReset();
    h.regs[DSTS] = (h.regs[DSTS] & ~7u) | SPEED_HS;
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
    controlNoData(h, g, setupBytes(0x00, 5, 7, 0, 0));
    controlNoData(h, g, setupBytes(0x00, 9, 1, 0, 0));
  };
  const unsigned comm = 2 * 2;
  std::string serial[2], macHex[2], address[2];
  for (unsigned which = 0; which < 2; ++which) {
    FakeHal h;
    G g{};
    g.bind(&h, 2, kProduct, 0, true);
    h.regs[DSTS] = DSTS_DEVCTRLHLT;
    CHECK(g.init() && g.run(10));
    unitIdentityMutable() = legacyIdentity();
    CHECK(setUnitHwSerial(which ? "0c0d0093" : "0a0b00c3", 9));
    enumerate(h, g);
    serial[which] = controlIn(h, g, setupBytes(0x80, 6, 0x0300 + kStrSerial, 0x0409, 255));
    macHex[which] = controlIn(h, g, setupBytes(0x80, 6, 0x0300 + kStrNetMac, 0x0409, 255));
    address[which] = controlIn(h, g, setupBytes(0xa1, ncm::GET_NET_ADDRESS, 0, comm, 6));
    CHECK(serial[which] == std::string("\x1c\x03", 2) + utf16Of(which ? "PIANO0C0D0093" : "PIANO0A0B00C3"));
    CHECK(macHex[which] == std::string("\x1a\x03", 2) + utf16Of(which ? "025049410093" : "0250494100C3"));
    CHECK(address[which].size() == 6 && std::memcmp(address[which].data(), which ? "\x02\x50\x49\x41\x00\x93" : "\x02\x50\x49\x41\x00\xc3", 6) == 0);
    // The device descriptor is untouched (its iSerialNumber stays index 3, bcdUSB..iProduct as ever).
    std::string dev = controlIn(h, g, setupBytes(0x80, 6, 0x0100, 0, 18));
    CHECK(fnv(dev) == 0x12889be8 && uint8_t(dev[16]) == kStrSerial);
  }
  CHECK(serial[0] != serial[1] && macHex[0] != macHex[1] && address[0] != address[1]);   // pairwise distinct

  // The parser: the generator's NUL-ended string, uppercase input, junk and wrong lengths refused (the identity stands).
  unitIdentityMutable() = legacyIdentity();
  CHECK(!setUnitHwSerial("0a0b00c", 8) && !std::strcmp(unitIdentity().serial, "PIANODBG"));
  CHECK(!setUnitHwSerial("0a0b00c30", 9) && !setUnitHwSerial("0a0b00cg", 8) && !setUnitHwSerial("0A0B00C3 ", 9));
  CHECK(setUnitHwSerial("0A0B00C3", 8));
  CHECK(!std::strcmp(unitIdentity().serial, "PIANO0A0B00C3") && unitIdentity().netHostMac[5] == 0xc3);
  // Missing property: the legacy identity everywhere, byte for byte (the golden tests hold it, said again here).
  unitIdentityMutable() = legacyIdentity();
  CHECK(!std::strcmp(unitIdentity().serial, kStrings[kStrSerial]));
  CHECK(!std::memcmp(unitIdentity().netDeviceMac, kNetDeviceMac, 6) && !std::memcmp(unitIdentity().netHostMac, kNetHostMac, 6));
  CHECK(!std::strcmp(unitIdentity().netMacHex, kStrings[kStrNetMac]));
  uint8_t buf[64];
  CHECK(stringDescriptor(buf, sizeof buf, kStrSerial, kStringCount) == 2 + 2 * 8 &&
        !std::memcmp(buf + 2, utf16Of("PIANODBG").data(), 16));
  std::printf("unit identity: the two pads' table, the escape over the whole fixed-MAC set (kFixedMacs, the shared contract), "
              "the parser, an enumerated core, the legacy fallback\n");
}

// A suspended link (DSTS link state 3 or 5) with the device NOT configured (pad2, REA-pad2-dwc3-nohost.md): the host gave up before
// SET_CONFIGURATION and left its port suspended, nothing on the bus ever stirs, and the only way back is a soft disconnect/connect.
// (a) after Gadget::kSuspNotConfiguredUs the bounded reconnect runs (soft connect again, counters kept); (b) a CONFIGURED link in U3 (the
// host's selective suspend) never gets one, nor does a core that is halted or one the caller marks as not its to touch (sleep kept,
// hand-off); (c) with the host never coming back the attempts back off (gaps of 10 s, 20 s, 40 s, then 60 s) and never exceed kSuspMaxPerMinute in
// 60 s; (d) the host configuring the device after an attempt counts as recovered and starts the back-off over.
static void suspendedNotConfigured(unsigned state)
{
  const uint64_t kThreshold = G::kSuspNotConfiguredUs;
  auto fresh = [&](FakeHal &h, G &g) {
    g.bind(&h, kPorts, kProduct, 0, true);
    h.regs[DSTS] = DSTS_DEVCTRLHLT;
    CHECK(g.init() && g.run(10));
    h.hostReset();
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
    controlNoData(h, g, setupBytes(0, 5, 7, 0, 0));   // addressed, not configured
    CHECK(!g.configured() && g.stats.connects);
  };
  {   // SETUP went quiet on an active link: the other tick() reconnect path.
    FakeHal h;
    G g{};
    fresh(h, g);
    h.regs[DSTS] &= ~(0xfu << 18);
    h.now += 10001000;
    CompletionIrqRoute line;
    const auto device = +[] {};
    CHECK(line.bind(device) && line.arm(device, true) && line.select() == device);
    const auto drain = [&] { return line.quiesce(device); };
    g.tick(true, drain);
    CHECK(!g.stats.reconnects && !line.armed && (h.regs[DCTL] & DCTL_RUN_STOP));
    line.complete();
    g.tick(true, drain);
    CHECK(g.stats.reconnects == 1 && !g.wedged() && !line.armed);
    CHECK(line.arm(device, true));
  }
  // (a) threshold, one attempt, counters kept.
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    const unsigned startcfg = h.count(CMD_DEPSTARTCFG, 0), connects = g.stats.connects, setups = g.stats.setups;
    h.regs[DSTS] = (h.regs[DSTS] & ~(0xfu << 18)) | (state << 18);
    step(g);
    h.now += kThreshold / 2;
    step(g);
    CHECK(g.stats.suspReconnects == 0 && h.count(CMD_DEPSTARTCFG, 0) == startcfg);   // not for the first seconds
    h.now += kThreshold / 2 + 1000;
    CompletionIrqRoute line;
    const auto device = +[] {};
    CHECK(line.bind(device) && line.arm(device, true) && line.select() == device);
    const auto drain = [&] { return line.quiesce(device); };
    g.tick(true, drain);
    CHECK(!g.stats.suspReconnects && !line.armed && (h.regs[DCTL] & DCTL_RUN_STOP));
    line.complete();
    g.tick(true, drain);
    CHECK(g.stats.suspReconnects == 1 && h.count(CMD_DEPSTARTCFG, 0) == startcfg + 1 && g.stats.suspReconnectFailed == 0);
    CHECK(!line.armed && line.arm(device, true));
    CHECK((h.regs[DCTL] & DCTL_RUN_STOP) && h.eps[0].active && h.trbType(0) == TRBCTL_CONTROL_SETUP && g.stats.address == 0);
    CHECK(g.stats.connects == connects && g.stats.setups == setups);   // the counters were kept
    step(g);
    CHECK(g.stats.suspReconnects == 1);   // not again at once
  }
  // (b) never when configured, halted, or the caller says no.
  {
    FakeHal h;
    G g{};
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.init() && g.run(10));
    attachComposite(h, g);
    const unsigned startcfg = h.count(CMD_DEPSTARTCFG, 0);
    h.regs[DSTS] = (h.regs[DSTS] & ~(0xfu << 18)) | (state << 18);
    for (unsigned i = 0; i < 300; ++i) {   // 5 minutes of a host's selective suspend
      h.now += 1000000;
      step(g);
    }
    CHECK(g.stats.suspReconnects == 0 && h.count(CMD_DEPSTARTCFG, 0) == startcfg && g.configured());
  }
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    const unsigned startcfg = h.count(CMD_DEPSTARTCFG, 0);
    h.regs[DSTS] = (h.regs[DSTS] & ~(0xfu << 18)) | (state << 18);
    for (unsigned i = 0; i < 120; ++i) {   // the sleep's kept state, a hand-off: the caller says the controller is not the gadget's
      h.now += 1000000;
      while (g.poll()) {}
      g.tick(false);
    }
    CHECK(g.stats.suspReconnects == 0 && h.count(CMD_DEPSTARTCFG, 0) == startcfg);
    CHECK(g.sleepDisconnect());   // halted core: the quiesce of a system sleep
    for (unsigned i = 0; i < 120; ++i) {
      h.now += 1000000;
      g.tick();
    }
    CHECK(g.stats.suspReconnects == 0 && h.count(CMD_DEPSTARTCFG, 0) == startcfg);
  }
  // (c) the host never returns: back-off, no storm. (d) then it configures the device: recovered, back-off starts over.
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    h.regs[DSTS] = (h.regs[DSTS] & ~(0xfu << 18)) | (state << 18);
    std::vector<uint64_t> at;
    const uint64_t t0 = h.now;
    for (unsigned i = 0; i < 600; ++i) {   // 10 minutes in 1 s steps
      h.now += 1000000;
      const unsigned before = g.stats.suspReconnects;
      step(g);
      h.regs[DSTS] = (h.regs[DSTS] & ~(0xfu << 18)) | (state << 18);   // the link stays suspended (the model's halt/run leave it)
      if (g.stats.suspReconnects != before) at.push_back(h.now - t0);
    }
    CHECK(at.size() >= 6 && at.size() <= 12);   // 10, 20, 40, then every 60 s: about 10 in 10 minutes
    for (size_t i = 0; i < at.size(); ++i)
      for (size_t j = i + 1; j < at.size(); ++j)
        if (j - i >= G::kSuspMaxPerMinute) CHECK(at[j] - at[i] >= 60000000);   // at most N in any 60 s
    CHECK(at.size() >= 5 && at[0] >= kThreshold && at[1] - at[0] >= 10000000 && at[2] - at[1] >= 20000000 &&
          at[3] - at[2] >= 40000000 && at[4] - at[3] >= 60000000);   // the gaps: 10 s (the threshold), 20, 40, then 60 s
    CHECK(g.stats.suspReconnects == at.size() && g.stats.suspReconnectFailed == 0 && g.stats.suspRecovered == 0);
    // The host comes back and configures the device.
    h.regs[DSTS] &= ~(0xfu << 18);
    h.hostReset();
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
    controlNoData(h, g, setupBytes(0, 5, 7, 0, 0));
    controlNoData(h, g, setupBytes(0, 9, 1, 0, 0));
    controlNoData(h, g, setupBytes(1, 11, 1, 2 * kPorts + 1, 0));
    step(g);
    CHECK(g.configured() && g.stats.suspRecovered == 1);
    // Unconfigured and suspended again: the first attempt comes after the threshold alone (the back-off started over).
    h.hostReset();
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
    controlNoData(h, g, setupBytes(0, 5, 7, 0, 0));
    CHECK(!g.configured());
    h.now += 2 * G::kSuspBackoffMaxUs;   // clear the per-minute window of the run above
    h.regs[DSTS] = (h.regs[DSTS] & ~(0xfu << 18)) | (state << 18);
    const unsigned attempts = g.stats.suspReconnects;
    step(g);
    h.now += kThreshold + 1000;
    step(g);
    CHECK(g.stats.suspReconnects == attempts + 1);
  }
}

// An NTB IN transfer the host never completes on a live link (pad2, REA-tx-after-busreset.md: after the Mac's port reset and its
// re-select of alternate 1 its NCM poller stopped reading bulk IN; the armed transfer never completed, netPump returned on its busy
// flag forever and TX idled, with the frame queue's stall/restart, while RX went on). (a) not before Gadget::kNetInStuckUs after the
// arm, then END TRANSFER|FORCERM on the NTB IN endpoint and the next NTB armed in the same pass; the host reads again with the
// sequence uninterrupted, RX (OUT) untouched, no wedge, a completion the core still owes for the ended transfer ignored; (b) the
// watch begins at each arm; (c) a suspended link (U3, early suspend) never fires: the armed NTB completes at resume as it was, and
// the watch starts over there; (d) END TRANSFER refused: wedged once, nothing on top of it, the controller recovery; (e) a host that
// never reads again: a note for each of the first fires, then a rare one.
static void stuckNtbIn()
{
  const uint64_t kStuck = G::kNetInStuckUs;
  // The USB thread passes only when the gadget asked for it (tickDueUs), and once at the end.
  auto elapse = [&](FakeHal &h, G &g, uint64_t us) {
    for (const uint64_t end = h.now + us; h.now < end;) {
      const uint64_t due = g.tickDueUs();
      h.now = !due || due > end ? end : due > h.now ? due : h.now + 1;
      step(g);
    }
  };
  auto fresh = [&](FakeHal &h, G &g) {
    g.bind(&h, kPorts, kProduct, 0, true);
    h.regs[DSTS] = DSTS_DEVCTRLHLT;
    CHECK(g.init() && g.run(10));
    attachComposite(h, g);
    for (unsigned i = 0; i < 2; ++i) {   // the two notifications of the alternate setting, read
      CHECK(h.eps[kNetNotifyPhys].active);
      h.complete(kNetNotifyPhys);
      step(g);
    }
    CHECK(!h.eps[kNetNotifyPhys].active && !h.eps[kNetInPhys].active && h.eps[kNetOutPhys].active);
  };
  auto readIn = [&](FakeHal &h, G &g, std::vector<std::string> frames, unsigned sequence) {
    CHECK(h.eps[kNetInPhys].active);
    std::vector<std::string> got;
    unsigned seq = 99;
    bool zlp = true;
    const std::string block = h.complete(kNetInPhys, std::string(), &zlp);
    step(g);
    CHECK(deviceNtb(block, got, &seq) && got == frames && seq == sequence && !zlp);
  };
  // (a) the watchdog, and what it leaves.
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    const unsigned ends = h.count(CMD_ENDTRANSFER, kNetInPhys), starts = h.count(CMD_STARTTRANSFER, kNetInPhys), stale = g.stats.stale;
    h.netTx.push_back(bytes(484, 60));   // a block ending on a packet boundary: a chained zero-length packet
    step(g);
    CHECK(h.eps[kNetInPhys].active && g.netStats.txNtbs == 1);
    h.netTx.push_back(bytes(90, 59));   // a second NTB enters the stalled ring
    elapse(h, g, kStuck - 1);
    CHECK(h.eps[kNetInPhys].active && g.stats.netInTimeouts == 0 && h.count(CMD_ENDTRANSFER, kNetInPhys) == ends);
    h.netTx.push_back(bytes(80, 61));   // first frame after the stalled ring is retired
    elapse(h, g, 1);
    CHECK(g.stats.netInTimeouts == 1 && h.count(CMD_ENDTRANSFER, kNetInPhys) == ends + 1 && !g.wedged());
    const FakeHal::Cmd *e = h.last(CMD_ENDTRANSFER, kNetInPhys);   // END TRANSFER with FORCERM, for the transfer's own resource
    CHECK(e && (e->word & 0xffff0fffu) == (CMD_ENDTRANSFER | DEPCMD_FORCERM | DEPCMD_CMDACT | depcmdParam(kNetInPhys + 1)));
    CHECK(e && !e->p0 && !e->p1 && !e->p2);
    CHECK(h.eps[kNetInPhys].active && h.count(CMD_STARTTRANSFER, kNetInPhys) == starts + 2);   // the next NTB, in the same pass
    // RX untouched: the OUT transfer queued before is still the one in flight, and a block from the host is delivered.
    CHECK(h.eps[kNetOutPhys].active && h.count(CMD_ENDTRANSFER, kNetOutPhys) == 0);
    h.complete(kNetOutPhys, hostNtb({bytes(64, 62)}, 0));
    step(g);
    CHECK(h.netRx.size() == 1 && h.netRx[0] == bytes(64, 62) && h.eps[kNetOutPhys].active);
    // A completion the core still owes for the ended transfer changes nothing for the new one.
    h.epEvent(kNetInPhys, EPT_XFER_COMPLETE);
    step(g);
    CHECK(g.stats.stale == stale + 1 && h.eps[kNetInPhys].active);
    // The host reads again: the frames after the lost NTB, the sequence going on.
    readIn(h, g, {bytes(80, 61)}, 2);
    h.netTx.push_back(bytes(70, 63));
    h.netTx.push_back(bytes(70, 64));
    step(g);
    readIn(h, g, {bytes(70, 63), bytes(70, 64)}, 3);
    CHECK(g.netStats.txNtbs == 4 && g.netStats.txFrames == 5 && g.netStats.txStartDrops == 0);   // the stuck NTB's frame is counted at its arm
    CHECK(!g.wedged() && g.stats.cmdErrors == 0 && g.stats.cmdTimeouts == 0 && g.stats.startErrors == 0);
  }
  // (b) the watch begins at each arm: nothing to arm at the watchdog's fire, and the next NTB gets its own interval.
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    h.netTx.push_back(bytes(60, 65));
    step(g);
    elapse(h, g, kStuck);
    CHECK(g.stats.netInTimeouts == 1 && !h.eps[kNetInPhys].active);
    elapse(h, g, 1500000);   // no transfer in flight
    h.netTx.push_back(bytes(60, 66));
    step(g);
    CHECK(h.eps[kNetInPhys].active && g.stats.netInTimeouts == 1);
    elapse(h, g, kStuck - 1);   // 3.5 s after the first NTB's arm: 2 s belong to this one
    CHECK(g.stats.netInTimeouts == 1 && h.eps[kNetInPhys].active);
    elapse(h, g, 1);
    CHECK(g.stats.netInTimeouts == 2 && !h.eps[kNetInPhys].active);
  }
  // (c) the host suspends the bus: it polls nothing, the NTB armed before is the one it reads at resume, and the watch starts
  // over at each resume.
  for (uint32_t state : {3u, 5u}) {
    FakeHal h;
    G g{};
    fresh(h, g);
    const auto suspend = [&](uint64_t us) {
      h.regs[DSTS] = state << 18;
      h.devEvent(DEVT_LINK_CHANGE, state);
      elapse(h, g, us);
      h.regs[DSTS] = SPEED_HS;   // resume, no link event
      step(g);
    };
    h.netTx.push_back(bytes(70, 67));
    step(g);
    elapse(h, g, 1500000);   // unread while the link is live
    suspend(15000000);
    elapse(h, g, kStuck - 1);   // 18.5 s after its arm by the clock: not 2 s on a live link since the resume
    CHECK(g.stats.netInTimeouts == 0 && h.eps[kNetInPhys].active && h.count(CMD_ENDTRANSFER, kNetInPhys) == 0);
    readIn(h, g, {bytes(70, 67)}, 0);   // the host reads the NTB armed before, as it was
    h.netTx.push_back(bytes(70, 68));
    step(g);
    suspend(15000000);   // armed, then the bus suspended at once
    elapse(h, g, kStuck - 1);
    CHECK(g.stats.netInTimeouts == 0 && h.eps[kNetInPhys].active);
    elapse(h, g, 1);   // 17 s after its arm by the clock, 2 s on a live link
    CHECK(g.stats.netInTimeouts == 1 && !h.eps[kNetInPhys].active);
  }
  // (d) END TRANSFER refused: the wedge, no command on top of it, the controller recovery.
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    h.netTx.push_back(bytes(60, 68));
    step(g);
    h.rejectEndPhys = kNetInPhys;
    const size_t mark = h.cmds.size();
    elapse(h, g, kStuck);
    CHECK(g.stats.netInTimeouts == 1 && g.wedged() && g.stats.wedges == 1 && g.stats.cmdErrors == 1 && h.eps[kNetInPhys].active);
    elapse(h, g, 3 * kStuck);
    CHECK(h.cmds.size() == mark + 1 && g.stats.netInTimeouts == 1);
    h.rejectEndPhys = 32;
    uint32_t waited = 0;
    CHECK(g.recover(true, &waited) && !g.wedged());
    attachComposite(h, g);
    h.netTx.push_back(bytes(60, 69));
    step(g);
    readIn(h, g, {bytes(60, 69)}, 0);
    CHECK(g.stats.netInTimeouts == 1 && g.stats.cmdErrors == 1);
  }
  // (e) the notes: each of the first 8, then every 128th (the controller not the gadget's to reconnect: netReconnect() has that).
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    const unsigned notes = h.notes;
    for (unsigned i = 1; i <= 129; ++i) {
      h.netTx.push_back(bytes(60, 70));
      for (unsigned pass = 0; pass < 2; ++pass) {   // one stuck NTB ended every 2 s
        while (g.poll()) {}
        g.pump();
        g.tick(false);
        if (!pass) h.now += kStuck;
      }
    }
    CHECK(!g.stats.netInReconnects);
    CHECK(g.stats.netInTimeouts == 129);
    CHECK(h.notes - notes == 9);
  }
  // (f) W-409 Mac host CDC-NCM bulk IN stall self-recovery:
  //     - A single transient 2 s timeout (streak 1) restarts TX without bouncing CDC-NCM carrier, and completing an NTB IN resets the streak.
  //     - A second consecutive 2 s timeout (streak 2, 4 s starvation) restarts TX and pulses NetworkConnection(0) -> ConnectionSpeedChange ->
  //       NetworkConnection(1) on kNetNotifyPhys so AppleUSBCDCNCM re-arms its bulk IN poller, then resumes TX cleanly (both via direct bulk IN
  //       polling and via SET_INTERFACE alt 0 -> 1); further unrecovered timeouts back off exponentially (streak 2, 4, 8, 16, 32, 64).
  {
    auto readLinkPulse = [&](FakeHal &h, G &g) {
      CHECK(h.eps[kNetNotifyPhys].active);
      const std::string disc = h.complete(kNetNotifyPhys);
      step(g);
      CHECK(disc.size() == 8 && uint8_t(disc[0]) == 0xa1 && uint8_t(disc[1]) == ncm::kNetworkConnection &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(disc.data()) + 2) == 0 &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(disc.data()) + 4) == 2 * kPorts &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(disc.data()) + 6) == 0);
      CHECK(h.eps[kNetNotifyPhys].active);
      const std::string spd = h.complete(kNetNotifyPhys);
      step(g);
      CHECK(spd.size() == 16 && uint8_t(spd[0]) == 0xa1 && uint8_t(spd[1]) == ncm::kSpeedChange &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(spd.data()) + 2) == 0 &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(spd.data()) + 4) == 2 * kPorts &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(spd.data()) + 6) == 8 &&
            ncm::rd32(reinterpret_cast<const uint8_t *>(spd.data()) + 8) > 0 &&
            ncm::rd32(reinterpret_cast<const uint8_t *>(spd.data()) + 8) == ncm::rd32(reinterpret_cast<const uint8_t *>(spd.data()) + 12));
      CHECK(h.eps[kNetNotifyPhys].active);
      const std::string conn = h.complete(kNetNotifyPhys);
      step(g);
      CHECK(conn.size() == 8 && uint8_t(conn[0]) == 0xa1 && uint8_t(conn[1]) == ncm::kNetworkConnection &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(conn.data()) + 2) == 1 &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(conn.data()) + 4) == 2 * kPorts &&
            ncm::rd16(reinterpret_cast<const uint8_t *>(conn.data()) + 6) == 0);
      CHECK(!h.eps[kNetNotifyPhys].active);
    };

    FakeHal h2;
    G g2{};
    fresh(h2, g2);
    // 1. Transient 2 s hiccup (streak 1): no link pulse; completing the next NTB resets streak so another single hiccup stays quiet too.
    h2.netTx.push_back(bytes(64, 80));
    step(g2);
    elapse(h2, g2, kStuck - 1);
    h2.netTx.push_back(bytes(64, 81));
    elapse(h2, g2, 1);
    CHECK(g2.stats.netInTimeouts == 1 && g2.stats.netInLinkPulses == 0 && !h2.eps[kNetNotifyPhys].active && h2.eps[kNetInPhys].active);
    readIn(h2, g2, {bytes(64, 81)}, 1);   // NTB IN completion resets streak to 0

    // Another single 2 s hiccup after completion: still streak 1 -> still 0 link pulses!
    h2.netTx.push_back(bytes(64, 82));
    step(g2);
    elapse(h2, g2, kStuck - 1);
    h2.netTx.push_back(bytes(64, 83));
    elapse(h2, g2, 1);
    CHECK(g2.stats.netInTimeouts == 2 && g2.stats.netInLinkPulses == 0 && !h2.eps[kNetNotifyPhys].active && h2.eps[kNetInPhys].active);

    // 2. Consecutive 2nd timeout without bulk IN completion (streak 2): restarts TX ring AND pulses CDC-NCM link!
    elapse(h2, g2, kStuck - 1);
    h2.netTx.push_back(bytes(64, 84));
    elapse(h2, g2, 1);
    CHECK(g2.stats.netInTimeouts == 3 && g2.stats.netInLinkPulses == 1 && h2.eps[kNetNotifyPhys].active && h2.eps[kNetInPhys].active);
    const uint32_t notifsBefore = g2.netStats.notifications;
    readLinkPulse(h2, g2);
    CHECK(g2.netStats.notifications == notifsBefore + 2);   // disconnect was already counted when armed, then speed + connect
    // Host bulk IN poller wakes on the pulse and reads the already-armed fresh NTB cleanly, resuming normal TX!
    readIn(h2, g2, {bytes(64, 84)}, 4);
    h2.netTx.push_back(bytes(64, 85));
    step(g2);
    readIn(h2, g2, {bytes(64, 85)}, 5);

    // 3. Back-off bound when host drains kNetNotifyPhys while leaving bulk IN unpolled: pulses at streak 2, 4, 8, 16, 32, 64 only, once
    //    the reconnects between them (netReconnect()) are spent.
    for (unsigned i = 0; i < 100 && g2.stats.netInReconnects < G::kNetReconnectMax; ++i) {
      h2.netTx.push_back(bytes(64, 89));
      step(g2);
      elapse(h2, g2, kStuck);
      if (g2.configured()) continue;
      attachComposite(h2, g2);
      for (unsigned n = 0; n < 2; ++n) {
        h2.complete(kNetNotifyPhys);
        step(g2);
      }
    }
    std::vector<unsigned> pulseStreaks;
    uint32_t prevPulses = g2.stats.netInLinkPulses;
    for (unsigned streak = 1; streak <= 64; ++streak) {
      h2.netTx.push_back(bytes(64, 90));
      step(g2);
      elapse(h2, g2, kStuck);
      if (g2.stats.netInLinkPulses != prevPulses) {
        CHECK(g2.stats.netInLinkPulses == prevPulses + 1);
        prevPulses = g2.stats.netInLinkPulses;
        pulseStreaks.push_back(streak);
        readLinkPulse(h2, g2);
      } else {
        CHECK(!h2.eps[kNetNotifyPhys].active);
      }
    }
    const std::vector<unsigned> expectedStreaks = {2, 4, 8, 16, 32, 64};
    CHECK(pulseStreaks == expectedStreaks);
    // And if the Mac responds by cycling SET_INTERFACE alt 0 -> 1, streak resets and TX resumes cleanly from sequence 0.
    controlNoData(h2, g2, setupBytes(0x01, 11, 0, 2 * kPorts + 1, 0));
    controlNoData(h2, g2, setupBytes(0x01, 11, 1, 2 * kPorts + 1, 0));
    for (unsigned i = 0; i < 2; ++i) {
      CHECK(h2.eps[kNetNotifyPhys].active);
      h2.complete(kNetNotifyPhys);
      step(g2);
    }
    h2.netTx.push_back(bytes(64, 91));
    step(g2);
    readIn(h2, g2, {bytes(64, 91)}, 0);
    CHECK(!g2.wedged() && g2.stats.cmdErrors == 0 && g2.stats.startErrors == 0);
  }
}

// The NTB IN watchdog's last step (pad2, 2026-12-30: 256 timeouts, only a reboot brought the network back): neither the restarts nor the
// link pulses bring one completed NTB IN, so the device disconnects softly and connects again (Linux dwc3_gadget_soft_disconnect,
// dwc3_gadget_soft_connect). (a) the sequence, the console and the user pipe back after the new enumeration, the attempts given back by
// a host that reads on; (b) not while the caller says no, the interrupt drains, EP0 is busy or the bus is suspended, and as soon as EP0
// is free; (c) a host that answers every pulse with SET_INTERFACE 0, 1; (d) a host that never reads, or one NTB per enumeration: after
// 8, 16 and 32 timeouts, then never again until a USB-C detach or a bus reset of the host's own; (e) no host; (f) a core that does not
// run again: the wedge, then the controller recovery; (g) what the core reported just before counts; (h) a system sleep in the middle; (i) one right after.
static void netReconnect()
{
  const unsigned consoleIn = physOf(bulkEp(kPortConsole), true), pipeIn = physOf(bulkEp(kPortPipe), true),
                 pipeOut = physOf(bulkEp(kPortPipe), false);
  const auto attach = [](FakeHal &h, G &g) {
    attachComposite(h, g);
    for (unsigned i = 0; i < 2; ++i) {
      h.complete(kNetNotifyPhys);
      step(g);
    }
    CHECK(!h.eps[kNetNotifyPhys].active && !h.eps[kNetInPhys].active);
  };
  const auto fresh = [&](FakeHal &h, G &g) {
    h.regs[GSNPSID] = 0x33313130;   // the tablet's core: a reconnect resets it (DCTL.CSFTRST)
    h.regs[DSTS] = DSTS_DEVCTRLHLT;
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.init() && g.run(10));
    attach(h, g);
  };
  const auto pass = [](G &g, bool reconnectOk = true, bool drained = true) {
    while (g.poll()) {}
    g.pump();
    g.tick(reconnectOk, [&] { return drained; });
  };
  // One NTB the host leaves unread for 2 s, its last pass as asked; the host takes the notifications.
  const auto timeout = [&](FakeHal &h, G &g, bool reconnectOk = true, bool drained = true) {
    const unsigned before = g.stats.netInTimeouts;
    h.netTx.push_back(bytes(64, 100));
    pass(g);
    h.now += G::kNetInStuckUs;
    pass(g, reconnectOk, drained);
    CHECK(g.stats.netInTimeouts == before + 1);
    while (g.configured() && h.eps[kNetNotifyPhys].active) {
      h.complete(kNetNotifyPhys);
      pass(g);
    }
  };
  // The host takes one NTB a second, for `seconds`.
  const auto reads = [&](FakeHal &h, G &g, unsigned seconds) {
    for (unsigned i = 0; i <= seconds; ++i) {
      if (i) h.now += 1000000;
      h.netTx.push_back(bytes(64, 99));
      pass(g);
      h.complete(kNetInPhys);
      pass(g);
    }
  };
  const auto unread = [&](FakeHal &h, G &g, unsigned timeouts) { while (timeouts--) timeout(h, g); };
  // (a)
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    for (unsigned round = 1; round <= 2; ++round) {   // the second round: the host read on after the first and gave the attempt back
      for (unsigned i = 1; i < G::kNetReconnectStreak; ++i) timeout(h, g);
      CHECK(g.stats.netInReconnects == round - 1 && g.stats.netInLinkPulses == 2 * round && g.configured());
      h.tx[kPortConsole] = "log";   // in flight to the host when the link drops
      h.tx[kPortPipe] = "shell";
      pass(g);
      CHECK(h.eps[consoleIn].active && h.eps[pipeIn].active);
      const uint64_t before = h.now;
      const unsigned resets = h.softResets, connects = g.stats.connects;
      timeout(h, g);
      CHECK(g.stats.netInReconnects == round && g.stats.netInLinkPulses == 2 * round && !g.wedged());
      CHECK(h.softResets == resets + 1 && h.now - before >= G::kNetInStuckUs + 300000);
      CHECK((h.regs[DCTL] & DCTL_RUN_STOP) && !(h.regs[DSTS] & DSTS_DEVCTRLHLT) && h.eps[0].active);
      CHECK(!g.configured() && !h.linkUp && g.stats.address == 0 && g.stats.connects == connects);
      CHECK(g.takeInUnconfirmed(kPortConsole) == 3);   // the console sends these again
      attach(h, g);
      h.tx[kPortConsole] = "again";
      h.tx[kPortPipe] = "prompt";
      h.netTx.clear();
      h.netTx.push_back(bytes(64, 101));
      h.rx[kPortPipe].clear();
      step(g);
      CHECK(h.complete(consoleIn) == "again" && h.complete(pipeIn) == "prompt");
      h.complete(pipeOut, "ls");
      std::vector<std::string> got;
      unsigned seq = 99;
      CHECK(g.stats.netInRecovered == round - 1);
      CHECK(deviceNtb(h.complete(kNetInPhys), got, &seq) && seq == 0 && got == std::vector<std::string>{bytes(64, 101)});
      step(g);
      CHECK(h.rx[kPortPipe] == "ls" && g.stats.netInRecovered == round);
      h.tx[kPortConsole].clear();
      reads(h, g, 16);   // as long as the 8 timeouts
      CHECK(g.stats.netInRecovered == round);
    }
    CHECK(g.stats.cmdErrors == 0 && g.stats.cmdTimeouts == 0 && g.stats.startErrors == 0 && g.stats.wedges == 0);
  }
  // (b)
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    for (unsigned i = 1; i < G::kNetReconnectStreak; ++i) timeout(h, g);
    h.netTx.push_back(bytes(64, 102));
    pass(g);
    h.now += G::kNetInStuckUs;
    pass(g, false);         // a system sleep asked for, a hand-off
    pass(g, true, false);   // the interrupt handler still runs
    CHECK(!g.stats.netInReconnects && g.configured() && g.stats.netInTimeouts == G::kNetReconnectStreak);
    // SET_CONFIGURATION again: from its SETUP to its status stage, then unconfigured NCM (alternate 0): nothing to time out.
    h.complete(0, setupBytes(0, 9, 1, 0, 0));
    pass(g);
    CHECK(!g.stats.netInReconnects && !g.netLinkUp());
    h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    pass(g);
    h.complete(1);
    pass(g);
    CHECK(!g.stats.netInReconnects && g.configured() && h.eps[0].active);
  }
  {   // a control transfer inside its data stage at the timeout: the reconnect waits for its end, no further timeout is needed
    FakeHal h;
    G g{};
    fresh(h, g);
    for (unsigned i = 1; i < G::kNetReconnectStreak; ++i) timeout(h, g);
    h.netTx.push_back(bytes(64, 103));
    pass(g);
    h.now += G::kNetInStuckUs;
    h.complete(0, setupBytes(0x80, 8, 0, 0, 1));
    pass(g);
    CHECK(g.ep0Active() && g.stats.netInTimeouts == G::kNetReconnectStreak && !g.stats.netInReconnects);
    h.complete(1);
    pass(g);
    h.epEvent(0, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    pass(g);
    CHECK(!g.stats.netInReconnects);
    h.complete(0);
    pass(g);
    CHECK(!g.ep0Active() && g.stats.netInReconnects == 1 && g.stats.netInTimeouts == G::kNetReconnectStreak && !g.wedged());
  }
  {   // asked for, then the bus suspended before it could run: the next timeout on a live link acts
    FakeHal h;
    G g{};
    fresh(h, g);
    unread(h, g, G::kNetReconnectStreak - 1);
    h.netTx.push_back(bytes(64, 103));
    pass(g);
    h.now += G::kNetInStuckUs;
    h.netTx.push_back(bytes(64, 104));
    pass(g, false);
    h.regs[DSTS] = 3u << 18;
    for (unsigned i = 0; i < 60; ++i) {   // a minute of the host's selective suspend
      h.now += 1000000;
      pass(g);
    }
    CHECK(!g.stats.netInReconnects && g.configured());
    h.regs[DSTS] = SPEED_HS;
    pass(g);
    CHECK(!g.stats.netInReconnects);   // the watch starts over at the resume
    h.now += G::kNetInStuckUs;
    pass(g);
    CHECK(g.stats.netInReconnects == 1 && !g.configured() && !g.wedged());
  }
  // (c)
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    for (unsigned i = 1; i <= G::kNetReconnectStreak; ++i) {
      CHECK(!g.stats.netInReconnects);
      const unsigned pulses = g.stats.netInLinkPulses;
      timeout(h, g);
      if (g.stats.netInLinkPulses == pulses) continue;
      controlNoData(h, g, setupBytes(1, 11, 0, 2 * kPorts + 1, 0));
      controlNoData(h, g, setupBytes(1, 11, 1, 2 * kPorts + 1, 0));
      for (unsigned n = 0; n < 2; ++n) {
        h.complete(kNetNotifyPhys);
        step(g);
      }
    }
    CHECK(g.stats.netInReconnects == 1 && !g.configured());
  }
  // (d)
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    std::vector<unsigned> at;
    unsigned since = 0;
    const auto run = [&](unsigned timeouts) {
      for (unsigned i = 0; i < timeouts; ++i) {
        const unsigned before = g.stats.netInReconnects;
        timeout(h, g);
        ++since;
        if (g.stats.netInReconnects == before) continue;
        at.push_back(since);
        since = 0;
        attach(h, g);
      }
    };
    run(600);
    CHECK((at == std::vector<unsigned>{8, 16, 32}) && g.configured() && !g.stats.netInRecovered);
    g.portDetached();
    run(1);   // the unread NTBs of before still count
    CHECK(g.stats.netInReconnects == 4 && !g.wedged() && g.stats.cmdErrors == 0);
    // No UCSI word: a new host's bus reset gives them back; the resets of the enumeration a reconnect causes do not (attach() has one,
    // a host may use two).
    attach(h, g);
    run(600);
    CHECK(g.stats.netInReconnects == 6);
    attach(h, g);
    at.clear();
    since = 0;
    run(600);
    CHECK((at == std::vector<unsigned>{8, 16, 32}) && g.stats.netInReconnects == 9);
  }
  {   // one NTB read after each enumeration: every one counts as a recovery, none gives the attempts back
    FakeHal h;
    G g{};
    fresh(h, g);
    for (unsigned i = 0; i < 600; ++i) {
      const unsigned before = g.stats.netInReconnects;
      timeout(h, g);
      if (g.stats.netInReconnects == before) continue;
      attach(h, g);
      reads(h, g, 0);
    }
    CHECK(g.stats.netInReconnects == 3 && g.stats.netInRecovered == 3 && g.configured());
    reads(h, g, 63);   // 32 timeouts: 64 s
    unread(h, g, 8);
    CHECK(g.stats.netInReconnects == 3);
    reads(h, g, 64);
    unread(h, g, 8);
    CHECK(g.stats.netInReconnects == 4);
  }
  // (e)
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    for (unsigned i = 1; i < G::kNetReconnectStreak; ++i) timeout(h, g);
    h.netTx.push_back(bytes(64, 105));
    pass(g);
    h.devEvent(DEVT_DISCONNECT);
    for (unsigned i = 0; i < 60; ++i) {
      h.now += 1000000;
      pass(g);
    }
    CHECK(!g.stats.netInReconnects && !g.hostThere());
  }
  {   // the link disconnected with no event yet: the timeouts count, the device stays as it is
    FakeHal h;
    G g{};
    fresh(h, g);
    h.regs[DSTS] = kLinkDisconnected << 18;
    for (unsigned i = 1; i <= 2 * G::kNetReconnectStreak; ++i) timeout(h, g);
    CHECK(!g.stats.netInReconnects && g.configured());
    h.regs[DSTS] = SPEED_HS;
    pass(g);
    CHECK(g.stats.netInReconnects == 1 && !g.configured());
  }
  // (f)
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    for (unsigned i = 1; i < G::kNetReconnectStreak; ++i) timeout(h, g);
    h.holdHalt = true;
    h.netTx.push_back(bytes(64, 106));
    pass(g);
    h.now += G::kNetInStuckUs;
    pass(g);
    CHECK(g.stats.netInReconnects == 1 && g.wedged() && g.stats.wedges == 1 && !g.configured() && !h.linkUp);
    h.holdHalt = false;
    uint32_t waited = 0;
    CHECK(g.recover(true, &waited) && !g.wedged() && g.stats.recoveries == 1 && g.stats.netInReconnects == 1);
    attach(h, g);
    h.netTx.assign(1, bytes(64, 107));
    step(g);
    h.complete(kNetInPhys);
    step(g);
    CHECK(g.stats.netInRecovered == 1);
  }
  // (g) between the pump and the interrupt's drain
  for (const bool read : {true, false}) {
    FakeHal h;
    G g{};
    fresh(h, g);
    unread(h, g, G::kNetReconnectStreak - 1);
    h.netTx.push_back(bytes(64, 108));
    pass(g);
    h.now += G::kNetInStuckUs;
    h.netTx.push_back(bytes(64, 109));   // the fresh NTB
    while (g.poll()) {}
    g.pump();
    CHECK(g.stats.netInTimeouts == G::kNetReconnectStreak && h.eps[kNetInPhys].active);
    const auto resets = h.softResets;
    g.tick(true, [&] {
      if (read) {
        h.complete(kNetInPhys);
        h.netTx.push_back(bytes(64, 110));
      } else {
        h.complete(0, setupBytes(1, 11, 0, 2 * kPorts + 1, 0));
      }
      return true;
    });
    CHECK(!g.stats.netInReconnects && h.softResets == resets && g.configured() && !g.wedged());
    if (read) {
      CHECK(h.eps[kNetInPhys].active);   // the event is taken: the next NTB went out in the same pass
      h.complete(kNetInPhys);
    } else {
      h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
      pass(g);
      h.complete(1);
    }
    for (unsigned i = 0; i < 10; ++i) {
      pass(g);
      h.now += 1000000;
    }
    CHECK(!g.stats.netInReconnects && g.configured() && g.netLinkUp() == read);
    if (read) unread(h, g, G::kNetReconnectStreak - 1);
    CHECK(!g.stats.netInReconnects);
  }
  // (h) asked at each point of the reconnect: the thread answers within setPowerState's 500 ms, the core halted and not wedged; then the
  // sleep goes on (and the wake's takeover starts the counters over: finding nothing to recover), or a wake overtakes it.
  for (unsigned at = 1; at <= 17; ++at) {
    for (const bool overtaken : {false, true}) {
      FakeHal h;
      G g{};
      fresh(h, g);
      unread(h, g, G::kNetReconnectStreak - 1);
      h.netTx.push_back(bytes(64, 111));
      pass(g);
      h.now += G::kNetInStuckUs;
      while (g.poll()) {}
      g.pump();
      unsigned asked = 0;
      uint64_t since = 0;
      const auto drained = [] { return true; };
      g.tick(true, drained, [&] {
        if (++asked == at) since = h.now;
        return asked >= at;
      });
      CHECK(asked == at && g.stats.netInReconnects == 1 && !g.wedged() && !g.configured());
      CHECK(!(h.regs[DCTL] & DCTL_RUN_STOP) && (h.regs[DSTS] & DSTS_DEVCTRLHLT) && g.tickDueUs());
      g.tick(false, drained);   // the sleep still pending
      CHECK(!(h.regs[DCTL] & DCTL_RUN_STOP));
      if (overtaken) {
        pass(g);
        CHECK(g.stats.netInReconnects == 1 && (h.regs[DCTL] & DCTL_RUN_STOP) && h.eps[0].active);
        attach(h, g);
        reads(h, g, 0);
        CHECK(g.stats.netInRecovered == 1 && g.stats.wedges == 0);
        continue;
      }
      CHECK(g.sleepDisconnect() && h.now - since < 500000 - 250000);
      h.now += 1000000;
      uint32_t waited = 0;
      g.bind(&h, kPorts, kProduct, 0, true);   // takeover()
      CHECK(g.halt(100) && g.softReset(true, &waited) && g.init() && g.run(50));
      attach(h, g);
      reads(h, g, 0);
      CHECK(!g.stats.netInReconnects && !g.stats.netInRecovered && !g.stats.wedges);
      unread(h, g, G::kNetReconnectStreak);
      CHECK(g.stats.netInReconnects == 1);   // and the attempts
    }
  }
  // (i) a reconnect that went through, a short sleep before the host read anything, the wake: its counters start at 0, so the first NTB
  // read is no recovery, and the attempt is given back (the wake's bus reset comes too soon after the restart to do that).
  {
    FakeHal h;
    G g{};
    fresh(h, g);
    unread(h, g, G::kNetReconnectStreak);
    CHECK(g.stats.netInReconnects == 1 && !g.configured());
    attach(h, g);
    CHECK(g.sleepDisconnect());
    h.now += 1000000;
    uint32_t waited = 0;
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.halt(100) && g.softReset(true, &waited) && g.init() && g.run(50));
    attach(h, g);
    reads(h, g, 0);
    CHECK(!g.stats.netInReconnects && !g.stats.netInRecovered);
    unread(h, g, G::kNetReconnectStreak);
    CHECK(g.stats.netInReconnects == 1);
  }
}

// Linux dwc3_gadget_soft_disconnect: the data endpoints' transfers end with EP0 still in service. A SETUP the host sends in one of the
// END TRANSFER waits, or while the core halts, finds its TRB and is refused; with none armed the core takes no END TRANSFER any more
// (FakeHal's fsm). For each user of quiesce(), and with a control transfer's data stage under way.
static void teardownKeepsEp0()
{
  for (unsigned user = 0; user < 3; ++user)
    for (const bool dataStage : {false, true})
      for (unsigned nth = 1; nth <= 8; ++nth) {
        FakeHal h;
        G g{};
        h.regs[GSNPSID] = 0x33313130;
        h.regs[DSTS] = DSTS_DEVCTRLHLT;
        h.haltNeedsAck = h.endBeforeHalt = h.fsm = true;
        g.bind(&h, kPorts, kProduct, 0, true);
        CHECK(g.init() && g.run(10));
        attachComposite(h, g);
        h.complete(kNetNotifyPhys);
        h.tx[kPortConsole] = "x";
        h.netTx.push_back(bytes(64, 1));
        step(g);
        if (dataStage) {
          if (user == 2) continue;   // reconnect() runs between control transfers only
          CHECK(h.hostSetup(setupBytes(0x80, 6, 0x100, 0, 18)));
          step(g);
          CHECK(g.ep0Active());
        }
        const unsigned stalls = g.stats.stalls;
        unsigned waits = 0;
        bool sent = false;
        h.during = [&](unsigned us) {
          if (us != 1000 || ++waits != nth || sent || !(h.regs[DCTL] & DCTL_RUN_STOP)) return;
          sent = true;
          h.hostSetup(setupBytes(0x80, 0, 0, 0, 2));
        };
        const bool ok = user == 0 ? g.sleepDisconnect() : user == 1 ? g.quiesceForHandoff() : g.reconnect([] { return false; });
        h.during = nullptr;
        CHECK(ok && !g.wedged() && !h.stuckCmds && !g.stats.cmdTimeouts && !g.stats.cmdErrors && !g.configured());
        CHECK(g.stats.stalls == stalls + unsigned(sent) && (nth > 4 || sent));
        if (user < 2) CHECK((h.regs[DSTS] & DSTS_DEVCTRLHLT) && g.sleepConnect());
        attachComposite(h, g);
      }
}

// ------------------------------------------------------------------------ a UCSI-confirmed USB-C detach (UsbcPresence.h)
// The kernel's glue (PianoDwc3.cpp followPort) on the fake: the QSCRATCH override as its two words, the budgets as the gadget's
// reconnect budget (portDetached). Adapted scenario from onepluspad-2pro-macos 3a7ddf2/9a47cd2 (BSD-2-Clause-Patent).
struct OverrideGlue {
  uint32_t hs = kSessionHsBits | 0x00010000u, ss = kSessionSsBits | 0x00000100u;   // the takeover set it (other bits kept)
  unsigned writes = 0, budgets = 0;
};
static uint32_t presenceWord(uint32_t detaches, uint32_t state) { return detaches << 2 | state; }
static FollowDo followPass(FakeHal &h, G &g, UsbcFollow &f, OverrideGlue &q, bool current, uint32_t word, bool writable = true)
{
  bool budgets = false;
  const bool live = writable && g.hostDrives();
  const FollowDo d = f.step(current, word, live, writable, h.now, &budgets);
  if (budgets) {
    g.portDetached();
    ++q.budgets;
  }
  if (d != FollowDo::none) {
    const SessionWords w = sessionWords(q.hs, q.ss, d == FollowDo::set);
    q.ss = w.ss;
    q.hs = w.hs;
    ++q.writes;
    f.done(d, word, true, &budgets);
    if (budgets) {
      g.portDetached();
      ++q.budgets;
    }
  }
  return d;
}

static void ucsiDetach()
{
  using P = UsbcPresence;
  // (a) No word (piano-usbhost < 4, PianoUsbHost absent) or one out of date: nothing, whatever it held; disabled: nothing at all.
  {
    FakeHal h;
    G g{};
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.init() && g.run(10));
    attachComposite(h, g);
    UsbcFollow f;
    OverrideGlue q;
    for (uint32_t n = 0; n < 8; ++n) CHECK(followPass(h, g, f, q, false, presenceWord(n, P::kEmpty)) == FollowDo::none);
    h.regs[DSTS] = 3u << 18;   // even with no host on the bus
    for (uint32_t n = 0; n < 8; ++n) CHECK(followPass(h, g, f, q, false, presenceWord(n, P::kEmpty)) == FollowDo::none);
    CHECK(q.writes == 0 && q.budgets == 0 && !f.counted && sessionOverrideOn(q.hs, q.ss));
    UsbcFollow off;
    off.enabled = false;
    CHECK(followPass(h, g, off, q, true, presenceWord(0, P::kHost)) == FollowDo::none);
    CHECK(followPass(h, g, off, q, true, presenceWord(1, P::kEmpty)) == FollowDo::none && q.writes == 0 && q.budgets == 0);
  }
  // (b) The debug Mac on the NCM link (piano-usb=3, en2): a late detach, a stale "empty" report and an unknown port never end it.
  {
    FakeHal h;
    G g{};
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.init() && g.run(10));
    attachComposite(h, g);
    h.regs[DSTS] = SPEED_HS;   // link ON
    CHECK(g.sessionLive() && g.netLinkUp());
    UsbcFollow f;
    OverrideGlue q;
    CHECK(followPass(h, g, f, q, true, presenceWord(4, P::kHost)) == FollowDo::none && f.seen == 4);   // the baseline
    const auto links = h.linkEvents;
    // a detach seen only after the port is in use again: the budgets back, the session left as it is
    CHECK(followPass(h, g, f, q, true, presenceWord(5, P::kHost)) == FollowDo::none && f.stale == 1 && q.budgets == 1 && f.seen == 5);
    // a stale (or wrong) "empty" while the Mac drives the bus: never cleared, however long it reads so
    for (unsigned i = 0; i < 40; ++i) {
      h.now += 500000;
      step(g);
      CHECK(followPass(h, g, f, q, true, presenceWord(6, P::kEmpty)) == FollowDo::none);
    }
    CHECK(q.writes == 0 && f.deferred == 1 && f.seen == 5 && sessionOverrideOn(q.hs, q.ss));
    // nothing known (UCSI away, a held indication): nothing either
    CHECK(followPass(h, g, f, q, true, presenceWord(6, P::kUnknown)) == FollowDo::none);
    CHECK(followPass(h, g, f, q, false, 0) == FollowDo::none && q.writes == 0);
    // the session still carries traffic both ways
    h.netTx.push_back(bytes(300, 60));
    step(g);
    const auto ntb = h.complete(kNetInPhys);
    std::vector<std::string> frames;
    unsigned sequence = 99;
    CHECK(deviceNtb(ntb, frames, &sequence) && frames == std::vector<std::string>{bytes(300, 60)});
    h.complete(kNetOutPhys, hostNtb({bytes(90, 61)}, 0));
    step(g);
    CHECK(!h.netRx.empty() && h.netRx.back() == bytes(90, 61));
    CHECK(g.configured() && g.netLinkUp() && h.linkUp && h.linkEvents == links && (h.regs[DCTL] & DCTL_RUN_STOP));
    // and nothing while not writable (asleep, unclocked, lent), even with the host gone
    h.regs[DSTS] = 3u << 18;
    CHECK(followPass(h, g, f, q, true, presenceWord(6, P::kEmpty), false) == FollowDo::none && q.writes == 0);
  }
  // (c) The Mac unplugged: the link suspends (the override held), UCSI confirms the empty port: the override cleared with RUN_STOP,
  // the event buffer and the endpoints left as they are; the next partner (or a port not known) sets it again, and the device
  // enumerates afresh on the same core.
  {
    FakeHal h;
    G g{};
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.init() && g.run(10));
    attachComposite(h, g);
    h.regs[DSTS] = SPEED_HS;
    UsbcFollow f;
    OverrideGlue q;
    const uint32_t hsOther = q.hs & ~kSessionHsBits, ssOther = q.ss & ~kSessionSsBits;
    CHECK(followPass(h, g, f, q, true, presenceWord(0, P::kHost)) == FollowDo::none);
    h.regs[DSTS] = 3u << 18;   // no SOFs: suspended
    h.devEvent(DEVT_LINK_CHANGE, 3);
    step(g);
    CHECK(!g.sessionLive());
    const auto cmds = h.cmds.size();
    const uint32_t dctl = h.regs[DCTL];
    CHECK(followPass(h, g, f, q, true, presenceWord(1, P::kEmpty)) == FollowDo::clear);
    CHECK(q.writes == 1 && !(q.hs & kSessionHsBits) && !(q.ss & kSessionSsBits) && (q.hs & ~kSessionHsBits) == hsOther &&
          (q.ss & ~kSessionSsBits) == ssOther);
    CHECK(h.cmds.size() == cmds && h.regs[DCTL] == dctl && (h.regs[DCTL] & DCTL_RUN_STOP));
    CHECK(f.ended == 1 && !f.session() && q.budgets == 1 && f.seen == 1);
    for (unsigned i = 0; i < 10; ++i) CHECK(followPass(h, g, f, q, true, presenceWord(1, P::kEmpty)) == FollowDo::none);   // once
    CHECK(q.writes == 1);
    // the core sees the session end
    h.devEvent(DEVT_DISCONNECT);
    step(g);
    CHECK(!g.configured() && !g.netLinkUp() && !h.linkUp);
    // the next attach: UCSI not yet settled (unknown) leaves the override off; a peripheral too; the computer sets it again
    CHECK(followPass(h, g, f, q, true, presenceWord(1, P::kUnknown)) == FollowDo::none && f.dueUs() == h.now + UsbcFollow::kWaitUs);
    CHECK(followPass(h, g, f, q, true, presenceWord(1, P::kPeripheral)) == FollowDo::none && !f.dueUs());
    CHECK(followPass(h, g, f, q, true, presenceWord(1, P::kHost)) == FollowDo::set && sessionOverrideOn(q.hs, q.ss) && f.rearmed == 1 &&
          q.writes == 2);
    h.regs[DSTS] = SPEED_HS;
    attachComposite(h, g);
    CHECK(g.configured() && g.netLinkUp() && g.sessionLive() && (h.regs[DCTL] & DCTL_RUN_STOP));
    // a publisher that stops while the override is off: it comes back by the clock
    CHECK(followPass(h, g, f, q, true, presenceWord(1, P::kHost)) == FollowDo::none);
    h.regs[DSTS] = 3u << 18;
    CHECK(followPass(h, g, f, q, true, presenceWord(2, P::kEmpty)) == FollowDo::clear && !sessionOverrideOn(q.hs, q.ss));
    CHECK(followPass(h, g, f, q, false, 0) == FollowDo::none);
    h.now = f.dueUs() - 1;
    CHECK(followPass(h, g, f, q, false, 0) == FollowDo::none);
    ++h.now;
    CHECK(followPass(h, g, f, q, false, 0) == FollowDo::set && sessionOverrideOn(q.hs, q.ss) && q.writes == 4);
    // a takeover (a wake, reclaim, cold restart) writes what the port asks for: nothing to write after it
    CHECK(!f.takeOver(true, presenceWord(3, P::kEmpty), h.now));
    CHECK(followPass(h, g, f, q, true, presenceWord(3, P::kEmpty)) == FollowDo::none);
    CHECK(!f.takeOver(true, presenceWord(3, P::kPeripheral), h.now) && f.takeOver(true, presenceWord(3, P::kHost), h.now));
    CHECK(followPass(h, g, f, q, true, presenceWord(3, P::kHost)) == FollowDo::none && q.writes == 4);
  }
  // (c2) A stale "empty" held back for a live host, then the NTB IN watchdog's own reconnect: the gap it makes is no detach. A port that
  // is really empty after it is acted on once the host had its time to come back.
  for (const bool host : {true, false}) {
    FakeHal h;
    G g{};
    h.regs[GSNPSID] = 0x33313130;
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.init() && g.run(10));
    attachComposite(h, g);
    h.regs[DSTS] = SPEED_HS;
    UsbcFollow f;
    OverrideGlue q;
    CHECK(followPass(h, g, f, q, true, presenceWord(4, P::kHost)) == FollowDo::none);
    CHECK(followPass(h, g, f, q, true, presenceWord(5, P::kEmpty)) == FollowDo::none && f.deferred == 1);
    for (unsigned i = 0; i < G::kNetReconnectStreak; ++i) {
      while (h.eps[kNetNotifyPhys].active) {
        h.complete(kNetNotifyPhys);
        step(g);
      }
      h.netTx.push_back(bytes(64, 1));
      step(g);
      h.now += G::kNetInStuckUs;
      step(g);
    }
    CHECK(g.stats.netInReconnects == 1 && !g.configured());
    CHECK(followPass(h, g, f, q, true, presenceWord(5, P::kEmpty)) == FollowDo::none && !q.writes);
    if (host) {
      h.now += 200000;
      attachComposite(h, g);
      h.now += 60000000;
      CHECK(followPass(h, g, f, q, true, presenceWord(5, P::kEmpty)) == FollowDo::none && !q.writes && f.deferred == 1);
      continue;
    }
    h.regs[DSTS] = 3u << 18;
    unsigned seconds = 0;
    while (followPass(h, g, f, q, true, presenceWord(5, P::kEmpty)) == FollowDo::none && ++seconds < 60) {
      h.now += 1000000;
      step(g);
    }
    CHECK(seconds == 10 && q.writes == 1 && !f.session());
  }
  // (d) The reconnect budget comes back at a detach: a host that spent it (no request for 10 s, never configured, 3 times) leaves
  // the next one a full budget.
  {
    FakeHal h;
    G g{};
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.init() && g.run(10));
    UsbcFollow f;
    OverrideGlue q;
    CHECK(followPass(h, g, f, q, true, presenceWord(0, P::kHost)) == FollowDo::none);
    auto stuckHost = [&] {
      h.devEvent(DEVT_RESET);
      h.devEvent(DEVT_CONNECT_DONE);
      step(g);
      controlNoData(h, g, setupBytes(0, 5, 3, 0, 0));
      CHECK(!g.configured());
    };
    stuckHost();
    for (unsigned i = 1; i <= 4; ++i) {
      h.now += 11000000;
      step(g);
      CHECK(g.stats.reconnects == (i < 3 ? i : 3));
      if (i < 3) stuckHost();
    }
    CHECK(g.stats.reconnects == 3);   // spent
    h.regs[DSTS] = 3u << 18;
    CHECK(followPass(h, g, f, q, true, presenceWord(1, P::kEmpty)) == FollowDo::clear && q.budgets == 1);
    CHECK(followPass(h, g, f, q, true, presenceWord(1, P::kHost)) == FollowDo::set);
    h.regs[DSTS] = SPEED_HS;
    stuckHost();
    h.now += 11000000;
    step(g);
    CHECK(g.stats.reconnects == 1);   // the budget was given back
  }
}

static void hostReturn()
{
  using namespace pianousbhost;
  FakeHal h;
  G g{};
  constexpr unsigned ports = 2;
  g.bind(&h, ports, kProduct, 0, true);
  h.regs[DSTS] = DSTS_DEVCTRLHLT;
  auto takeover = [&] {
    uint32_t waited = 0;
    CHECK(g.softReset(true, &waited) && g.init() && g.run(10));
  };
  auto macEnumerates = [&](uint16_t address) {
    h.hostReset();
    h.regs[DSTS] = (h.regs[DSTS] & ~7u) | SPEED_HS;
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
    CHECK(controlIn(h, g, setupBytes(0x80, 6, 0x0100, 0, 18)).size() == 18);
    controlNoData(h, g, setupBytes(0, 5, address, 0, 0));
    controlNoData(h, g, setupBytes(0, 9, 1, 0, 0));
    CHECK(controlIn(h, g, setupBytes(0xa1, ncm::GET_NTB_PARAMETERS, 0, 2 * ports, 28)).size() == 28);
    controlNoData(h, g, setupBytes(1, 0x0b, 1, 2 * ports + 1, 0));
    CHECK(g.configured() && g.stats.address == address && g.netLinkUp() && h.linkUp && h.eps[kNetOutPhys].active);
  };
  takeover();
  macEnumerates(5);
  // The port's side as PianoUsbHost runs it (PortSession, the hand-off's words) against this gadget: the dock leaves in the middle of a
  // host session, the controller comes back, and the computer's console enumerates again on the same port.
  constexpr pianoucsi::ConnectorStatus dock{.partnerType = pianoucsi::kPartnerUfp, .connected = true}, none{};
  PortSession port;
  using Step = PortSession::Step;
  volatile uint32_t state = kHoDevice;
  uint32_t word = UsbcPresence::next(0, true, true, 2);
  CHECK(port.step(&dock, &word, 10) == Step::none);
  uint64_t now = port.deadline();
  CHECK(now && port.step(&dock, &word, now) == Step::start);
  CHECK(handoffDecide(state, kAskRelease) == HandoffDo::release && g.quiesceForHandoff());
  state = kHoReleased;
  h.regs[GCTL] = kPrtcapHost << kGctlPrtcapShift;
  CHECK(!g.netLinkUp() && !h.linkUp && !(h.regs[DCTL] & DCTL_RUN_STOP) && handoffCoreFree(true, state));
  port.done(Step::start, true);
  CHECK(!port.deadline() && port.step(&dock, &word, now + 3600000) == Step::none);   // as long as the dock is there

  word = UsbcPresence::next(word, true, false, 0);
  CHECK(port.step(&none, &word, now + 3600001) == Step::stop && port.ended);
  h.regs[GCTL] = GCTL_PRTCAP_DEVICE;
  CHECK(handoffClaimReclaim(state, kHoReleased, kAskReclaim));
  CHECK(handoffDecide(state, kAskReclaim) == HandoffDo::reclaim && !handoffSettled(kAskReclaim, state));
  takeover();
  state = kHoDevice;
  CHECK(handoffSettled(kAskReclaim, state));
  port.done(Step::stop, true);
  CHECK(!port.hosting && !port.barred && !port.deadline());
  macEnumerates(6);

  // The next dock, without a pass in between that saw the port empty.
  word = UsbcPresence::next(word, true, true, 2);
  CHECK(port.step(&dock, &word, now + 3700000) == Step::none && port.step(&dock, &word, port.deadline()) == Step::start);
  CHECK(handoffDecide(state, kAskRelease) == HandoffDo::release && g.quiesceForHandoff() && !h.linkUp);
  std::puts("host return: debug CDC-NCM enumerated again and the next session released");
}

// The USB thread sleeps until tickDueUs(): tick() acts then, and a state that names no time needs none.
// From onepluspad-2pro-macos a5be2fe9 (BSD-2-Clause-Patent), and the suspended link's reconnects.
static void tickDeadlines()
{
  FakeHal h;
  G g{};
  g.bind(&h, 2, kProduct);
  h.regs[DSTS] = DSTS_DEVCTRLHLT;
  h.now = 5000000;
  CHECK(g.init() && g.run(10));
  step(g);
  CHECK(!g.hostThere() && g.tickDueUs() == 0);   // running, no host
  auto connect = [&] {
    h.devEvent(DEVT_RESET);
    h.regs[DSTS] = (h.regs[DSTS] & ~7u) | SPEED_HS;
    h.devEvent(DEVT_CONNECT_DONE);
    step(g);
  };
  connect();
  CHECK(g.hostThere());
  sendSetup(h, g, setupBytes(0x80, 6, 0x0100, 0, 18));   // a status stage that never comes
  h.complete(1);
  step(g);
  h.now = g.tickDueUs() - 1;
  g.tick();
  CHECK(g.stats.ep0Timeouts == 0);
  h.now = g.tickDueUs();
  g.tick();
  CHECK(g.stats.ep0Timeouts == 1);
  controlNoData(h, g, setupBytes(0x00, 5, 5, 0, 0));
  controlNoData(h, g, setupBytes(0x00, 9, 1, 0, 0));
  CHECK(g.configured() && g.hostThere() && g.tickDueUs() == 0);   // a configured host that says nothing
  h.devEvent(DEVT_DISCONNECT);
  step(g);
  CHECK(!g.hostThere() && g.tickDueUs() == 0);
  // A host that stops asking half-way: the reconnects come by the deadlines alone, and the deadlines end.
  connect();
  controlNoData(h, g, setupBytes(0x00, 5, 6, 0, 0));
  unsigned wakes = 0;
  while (const uint64_t due = g.tickDueUs()) {
    if (due > h.now) h.now = due;
    step(g);
    if (++wakes > 1000) break;
  }
  CHECK(g.stats.reconnects == 3 && wakes < 100);
}

int main(int argc, char **argv)
{
  (void)argv;
  tickDeadlines();
  hostRoleRefused();
  sleepCycle(false, argc < 2);
  sleepCycle(true, argc < 2);
  hostReturn();
  wedgeScenarios(argc < 2);
  busSuspend(3);
  busSuspend(5);
  suspendedNotConfigured(3);
  suspendedNotConfigured(5);
  stuckNtbIn();
  netReconnect();
  teardownKeepsEp0();
  eventRingRecovery(0);
  eventRingRecovery(Layout::kEventBytes + 4);
  eventRingRecovery(7);
  eventRingRecovery(0, true);
  eventRingRecovery(1, true);
  permanentEventFault();
  for (unsigned checkpoint = 1; checkpoint <= 3; ++checkpoint) pauseRecoveryForSleep(checkpoint);
  ncmStartFailure(1, false);
  ncmStartFailure(2, false);
  ncmStartFailure(1, true);
  ucsiDetach();
  std::puts("UCSI-confirmed USB-C detach: no word, a late detach, a stale empty while the NCM link is live, unknown, not writable; "
            "the detach ends the session (override only), the next partner re-arms it, the reconnect budget comes back");
  std::puts("Host suspend/resume, suspended-link reconnect, event-ring recovery and NCM IN start faults: 16 scenarios");
  goldenDescriptors();
  unitIdentityTests(argc < 2);
  scenario(2, false, argc < 2);
  scenario(3, false, argc < 2);
  scenario(2, true, argc < 2);
  scenario(3, true, argc < 2);
  std::printf("%s: %u checks, %d failure(s)\n", failures ? "FAILED" : "ok", checks, failures);
  return failures ? 1 : 0;
}
