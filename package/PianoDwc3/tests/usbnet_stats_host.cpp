// SPDX-License-Identifier: BSD-2-Clause-Patent
// The USB network interface's statistics, end to end: NTBs from the host through the gadget core (Dwc3Gadget.h), PianoUsbNet.cpp
// and its thread to the stack, and frames from the stack through the family's queue and the driver to NTBs for the host.
// argv[1]: "skywalk" (macOS 27's interface) or "legacy" (XNU counts, the driver must not).
#include "UsbNetKpi.h"
#include "../PianoUsbNet.cpp"
#include "Dwc3FakeHal.h"

using namespace pianousb::dwc3;
using pianousb::test::FakeHal;
using pianousb::test::setupBytes;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::_Exit(1); } } while (0)

void pianonet::usbKick() {}   // the test runs the USB thread's turns itself

// ---- IOBasicOutputQueue: one frame at a time, a stalled one stays at the head ----
bool IOBasicOutputQueue::start() { std::lock_guard held(m); running = true; stalled = false; drain(); return true; }
bool IOBasicOutputQueue::stop() { std::lock_guard held(m); running = false; return true; }
bool IOBasicOutputQueue::service(IOOptionBits) { std::lock_guard held(m); stalled = false; drain(); return true; }
UInt32 IOBasicOutputQueue::flush()
{
  std::lock_guard held(m);
  const auto n = UInt32(waiting.size());
  for (mbuf_t p : waiting) delete p;
  waiting.clear();
  return n;
}
bool IOBasicOutputQueue::setCapacity(UInt32 n) { std::lock_guard held(m); capacity = n; drain(); return true; }
UInt32 IOBasicOutputQueue::getDropCount() { return drops; }
void IOBasicOutputQueue::enqueue(mbuf_t p)
{
  std::lock_guard held(m);
  if (waiting.size() >= capacity) { ++drops; delete p; return; }
  waiting.push_back(p);
  drain();
}
void IOBasicOutputQueue::drain()
{
  while (running && !stalled && !waiting.empty()) {
    if ((target->*action)(waiting.front(), nullptr) == kIOReturnOutputStall) { stalled = true; ++retries; return; }
    waiting.pop_front();   // the driver freed it
  }
}

static uint32_t gCapabilities;
bool IOEthernetController::attachInterface(IONetworkInterface **out, bool)
{
  auto *i = new IOEthernetInterface;
  i->controller = this;
  i->ifnet.capabilities = gCapabilities;
  *out = i;
  return true;
}

namespace {
// The USB thread's side, as PianoDwc3.cpp's KernelHal passes it on.
struct Hal : FakeHal {
  unsigned netTxNext(uint8_t *dst, unsigned room) { return pianonet::txNext(dst, room); }
  unsigned netRxSpace() { return pianonet::rxSpace(); }
  bool netRxFrame(const uint8_t *src, unsigned n) { return pianonet::rxFrame(src, n); }
  void netRxDone() { pianonet::rxDone(); }
  void netLink(bool up, uint32_t bps) { FakeHal::netLink(up, bps); pianonet::link(up, bps); }
};

Hal h;
Gadget<Hal> g;
constexpr unsigned kPortsUsed = 2, kComm = 2 * kPortsUsed;

void step() { g.poll(); g.pump(); }

void control(uint8_t request, uint16_t value, uint16_t index, uint8_t type = 0)
{
  h.complete(0, setupBytes(type, request, value, index, 0));
  step();
  h.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
  step();
  h.complete(1);
  step();
}

// Until the driver's thread sleeps with nothing left to do: every frame and link change so far has been handled and counted.
void settle()
{
  for (;;) {
    IOLockLock(gNetLock);
    const bool idle = gNetLock->sleepers && !gFromHost.used() && !gLinkChanged && !gTxGate.needsService();
    IOLockUnlock(gNetLock);
    if (idle) return;
    std::this_thread::yield();
  }
}

std::string frame(unsigned length, unsigned id) { return std::string(length, char('a' + id % 26)); }

std::string ntb(const std::vector<std::string> &frames, uint16_t sequence)
{
  std::string s(ncm::kNtbMax, '\0');
  auto *b = reinterpret_cast<uint8_t *>(s.data());
  ncm::NtbWriter w;
  w.begin(b, ncm::kNtbMax);
  for (const auto &f : frames) {
    std::memcpy(b + w.offset(), f.data(), f.size());
    w.add(unsigned(f.size()));
  }
  s.resize(w.finish(sequence));
  return s;
}

void fromMac(const std::string &transfer)
{
  h.complete(kNetOutPhys, transfer);
  step();
  settle();
}

// The Mac takes every NTB there is; returns its frames.
std::vector<std::string> toMac(unsigned *ntbs = nullptr)
{
  std::vector<std::string> got;
  for (step(); h.eps[kNetInPhys].active; step(), settle(), step()) {
    const std::string s = h.complete(kNetInPhys);
    const auto *b = reinterpret_cast<const uint8_t *>(s.data());
    const auto r = ncm::parseNtb16(b, uint32_t(s.size()), [&](uint32_t at, uint32_t n) { got.push_back(s.substr(at, n)); });
    CHECK(!r.error && !r.bad);
    if (ntbs) ++*ntbs;
  }
  return got;
}
}  // namespace

int main(int, char **argv)
{
  const bool skywalk = !std::strcmp(argv[1], "skywalk");
  gCapabilities = skywalk ? IFCAP_SKYWALK | 0x3 : 0x3;
  h.haltNeedsAck = false;
  g.bind(&h, kPortsUsed, kProduct, 0, true);
  uint32_t waited = 0;
  CHECK(g.softReset(true, &waited) && g.init() && g.run(50));
  IOService owner;
  CHECK(pianonet::init(&g.netStats, true) && pianonet::startThread(&owner));
  settle();
  CHECK(gNet);
  IOEthernetInterface *const i = gNet->interface();
  const Ifnet &s = i->ifnet;
  gNet->enable(i);
  h.devEvent(DEVT_CONNECT_DONE);
  step();
  control(5, 7, 0);
  control(9, 1, 0);
  control(11, 1, kComm + 1, 1);
  settle();
  CHECK(g.netLinkUp() && h.eps[kNetOutPhys].active);

  // What the interface must show. Without Skywalk the packets out are the family's to report, and this driver adds none.
  uint64_t in = 0, inBytes = 0, out = 0, outBytes = 0;
  const auto received = [&](const std::vector<std::string> &frames) {
    in += frames.size();
    for (const auto &f : frames) inBytes += f.size();
  };
  const auto exact = [&] {
    return s.ipackets == in && s.ibytes == inBytes && s.opackets == (skywalk ? out : 0) && s.obytes == outBytes &&
           i->input.size() == in;
  };
  const auto send = [&](const std::string &f) { i->output(f); ++out; outBytes += f.size(); };
  CHECK(exact());

  // One transfer that carries several frames: each frame once, no NTB header or padding in the bytes.
  std::vector<std::string> several = {frame(14, 0), frame(60, 1), frame(1514, 2), frame(577, 3), frame(1514, 4)};
  fromMac(ntb(several, 0));
  received(several);
  CHECK(exact());

  // Short transfers: a block whose length is "up to the short packet" counts; one cut off inside its block carries nothing.
  std::string open = ntb({frame(98, 5)}, 1);
  open[8] = open[9] = 0;
  fromMac(open);
  received({frame(98, 5)});
  CHECK(exact());
  std::string cut = ntb({frame(1514, 6), frame(1514, 7)}, 2);
  cut.resize(cut.size() / 2);
  fromMac(cut);
  CHECK(g.netStats.ntbErrors == 1 && exact());
  // An entry that is no Ethernet frame is not a packet; its neighbour is.
  std::string bad = ntb({frame(200, 8), frame(300, 9)}, 3);
  const unsigned ndp = ncm::rd16(reinterpret_cast<uint8_t *>(bad.data()) + 10);
  bad[ndp + 10] = 13;
  bad[ndp + 11] = 0;
  fromMac(bad);
  received({frame(300, 9)});
  CHECK(g.netStats.badDatagrams == 1 && exact());
  // No mbuf: the stack never had the frame.
  gNet->failAllocations = 1;
  fromMac(ntb({frame(400, 10), frame(401, 11)}, 4));
  received({frame(401, 11)});
  CHECK(exact());

  // Out: several frames in one NTB; a short one is padded on the wire only.
  unsigned ntbs = 0;
  send(frame(42, 0));   // starts an NTB of its own
  for (unsigned k = 1; k < 9; ++k) send(frame(900, k));
  auto sent = toMac(&ntbs);
  CHECK(sent.size() == 9 && ntbs < 9 && sent[0].size() == 60 && exact());

  // More than the ring holds: the family offers a stalled frame again, and it is still one packet.
  auto *queue = static_cast<IOBasicOutputQueue *>(gNet->queue);
  const unsigned stallsBefore = queue->retries;
  for (unsigned k = 0; k < 900; ++k) send(frame(1514, k));
  CHECK(queue->retries > stallsBefore && (!skywalk || s.opackets < out));   // the stalled ones are not packets yet
  sent = toMac();
  CHECK(sent.size() == 900 && exact());

  // The cable goes and comes back. The counters go on from where they were, and nothing from before is counted again.
  control(11, 0, kComm + 1, 1);
  settle();
  CHECK(!g.netLinkUp() && exact());
  i->output(frame(800, 1));   // no link: the family has counted its bytes out, the driver sends no packet
  outBytes += 800;
  CHECK(exact());
  control(11, 1, kComm + 1, 1);
  settle();
  CHECK(g.netLinkUp() && toMac().empty() && exact());
  several = {frame(70, 1), frame(71, 2)};
  fromMac(ntb(several, 0));
  received(several);
  send(frame(500, 3));
  CHECK(toMac().size() == 1 && exact());

  std::printf("usbnet_stats_host: %s: in %llu packets %llu bytes, out %llu packets %llu bytes, each once\n", argv[1],
              (unsigned long long)s.ipackets, (unsigned long long)s.ibytes, (unsigned long long)s.opackets, (unsigned long long)s.obytes);
  std::fflush(stdout);
  std::_Exit(0);   // the driver's thread runs for as long as the kext
}
