// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. dma_pipeline_host.cpp ../UsbIdentity.cpp -o /tmp/dma_pipeline_host && /tmp/dma_pipeline_host
#include "Dwc3FakeHal.h"
#include "../../PianoUsbHost/SmmuIdentity.h"
#include <algorithm>
#include <cstdlib>

using namespace pianousb;
using namespace pianousb::dwc3;
using namespace pianousb::ncm;
using pianousb::test::FakeHal;
using pianousb::test::setupBytes;

namespace {

unsigned checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)

struct Access {
  char op;
  uint32_t offset, value = 0;
  bool operator==(const Access &) const = default;
};

// In cacheable mode the device only sees bytes after a clean. Device writes
// stay invisible to the CPU until acquisition. In WC both view the same bytes.
struct DmaHal : FakeHal {
  DmaHal(unsigned smmu, bool request, uint32_t line)
      : cached(useCachedDma(smmu, request, line)), line(line) {}

  const bool cached;
  const uint32_t line;
  std::vector<uint8_t> cpu = std::vector<uint8_t>(Layout::kBytes, 0xa5);
  std::vector<Access> trace;
  unsigned cleaned = 0, invalidated = 0, wcBarriers = 0;

  uint8_t *dma() { return cached ? cpu.data() : mem.data(); }
  void cacheLine(CacheOp op, uintptr_t address)
  {
    const uint32_t off = uint32_t(address - base);
    CHECK(cached && address >= base && off % line == 0 && off + line <= Layout::kBytes);
    if (op == CacheOp::clean) {
      std::memcpy(mem.data() + off, cpu.data() + off, line);
      trace.push_back({'C', off, rd32(mem.data() + off + 12)});
      ++cleaned;
    } else {
      std::memcpy(cpu.data() + off, mem.data() + off, line);
      trace.push_back({'I', off});
      ++invalidated;
    }
  }
  void cacheBarrier() { trace.push_back({'S', 0}); }
  void uncachedBarrier() { trace.push_back({'W', 0}); ++wcBarriers; }
  void dmaPublish(uint32_t off, uint32_t len) { syncDma(*this, CacheOp::clean, base + off, len, line, cached); }
  void dmaAcquire(uint32_t off, uint32_t len) { syncDma(*this, CacheOp::cleanInvalidate, base + off, len, line, cached); }
  void wr(uint32_t off, uint32_t value)
  {
    trace.push_back({'M', off, value});
    FakeHal::wr(off, value);
  }
  void rxData(unsigned port, const uint8_t *src, unsigned len)
  {
    trace.push_back({'R', uint32_t(src - dma()), len});
    FakeHal::rxData(port, src, len);
  }
  bool netRxFrame(const uint8_t *src, unsigned len)
  {
    trace.push_back({'R', uint32_t(src - dma()), len});
    return FakeHal::netRxFrame(src, len);
  }

  unsigned pending(unsigned phys)
  {
    if (!eps[phys].active) return 0;
    unsigned count = 0;
    uint64_t at = eps[phys].trb;
    while (count < Layout::kNetSegments) {
      const auto *data = reinterpret_cast<const uint32_t *>(this->at(at));
      if (!(data[3] & TRB_HWO)) break;
      CHECK(!(data[3] & TRB_LST));
      const uint32_t *link = data + ((data[3] & TRB_CHN) ? 8 : 4);
      CHECK(link[3] == (TRB_HWO | trbCtl(TRBCTL_LINK)));
      at = uint64_t(link[1]) << 32 | link[0];
      ++count;
    }
    return count;
  }
};

void layout()
{
  for (uint32_t line : {64u, 128u}) {
    std::vector<bool> occupied(Layout::kBytes / line);
    const auto own = [&](uint32_t off, uint32_t len) {
      CHECK(len && off % line == 0 && off + len <= Layout::kBytes);
      for (unsigned index = off / line; index < (off + len + line - 1) / line; ++index) {
        CHECK(!occupied[index]);
        occupied[index] = true;
      }
    };
    own(Layout::kEvents, Layout::kEventBytes);
    for (unsigned phys = 0; phys < kPhys; ++phys) own(Layout::epTrb(phys), Layout::kEpTrbBytes);
    for (unsigned phys : {kNetInPhys, kNetOutPhys}) {
      for (unsigned i = 0; i < Layout::kNetSegments; ++i) own(Layout::netTrb(phys, i), 3 * Layout::kTrbBytes);
      for (unsigned i = 0; i < Layout::kNetSlots; ++i) own(Layout::netBuffer(phys, i), kNtbMax);
    }
    own(Layout::kSetup, 8);
    own(Layout::kZero, 1);
    own(Layout::kEp0, Layout::kEp0Bytes);
    own(Layout::kNetNotify, 16);
    for (unsigned port = 0; port < kPorts; ++port) {
      own(Layout::portOff(port) + Layout::kInOff, Layout::kInBytes);
      own(Layout::portOff(port) + Layout::kOutOff, Layout::kOutBytes);
    }
  }
  using pianousbhost::identityRange;
  constexpr uint64_t top = 1ull << 36;
  CHECK(Layout::kEpTrbs >= 16 && Layout::kNetSegments * 2 >= 16 && Layout::kNetSlots >= 2);
  CHECK(kNtbMax == 65536 && Layout::kBytes == 0x98000);
  CHECK(identityRange(2ull << 30, Layout::kBytes));
  CHECK(identityRange(top - Layout::kBytes, Layout::kBytes));
  CHECK(!identityRange(top - Layout::kBytes + 4096, Layout::kBytes));
  CHECK(!identityRange((2ull << 30) - 4096, Layout::kBytes));
}

void cacheRanges()
{
  CHECK(useCachedDma(2, true, 64) && useCachedDma(2, true, 128));
  CHECK(!useCachedDma(2, false, 64) && !useCachedDma(1, true, 64) && !useCachedDma(0, true, 64));
  CHECK(!useCachedDma(2, true, 256));
  DmaHal h(2, true, 64);
  h.dmaPublish(Layout::kEp0 + 63, 2);
  h.dmaAcquire(Layout::kEp0 + 1, 63);
  h.dmaAcquire(Layout::kEp0, 0);
  const std::vector<Access> want = {{'C', Layout::kEp0, 0xa5a5a5a5}, {'C', Layout::kEp0 + 64, 0xa5a5a5a5}, {'S', 0},
                                    {'I', Layout::kEp0}, {'S', 0}};
  CHECK(h.trace == want);
}

struct Session {
  DmaHal h;
  Gadget<DmaHal> g{};
  static constexpr uint16_t comm = 2 * kPorts;

  Session(unsigned smmu, bool requested, uint32_t line) : h(smmu, requested, line)
  {
    g.bind(&h, kPorts, kProduct, 0, true);
    CHECK(g.init() && g.run(50));
    CHECK((h.rd(DCFG) & DCFG_DEVSPD_MASK) == DCFG_SPEED_HS);
    h.devEvent(DEVT_CONNECT_DONE);
    step();
  }

  void step()
  {
    g.poll();
    CHECK(h.rd(GEVNTCOUNT) == 0 && !g.wedged());
    g.pump();
  }

  std::string control(uint8_t type, uint8_t request, uint16_t val, uint16_t index, uint16_t length = 0)
  {
    h.complete(0, setupBytes(type, request, val, index, length));
    step();
    std::string response;
    if (length) {
      CHECK(type & 0x80);
      response = h.complete(1);
      step();
    }
    const unsigned status = type & 0x80 ? 0 : 1;
    h.epEvent(status, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    step();
    h.complete(status);
    step();
    return response;
  }
};

const uint8_t *bytes(const std::string &s) { return reinterpret_cast<const uint8_t *>(s.data()); }

std::string block(const std::string &frame, unsigned n, uint16_t seq)
{
  std::string ntb(kNtbMax, '\0');
  NtbWriter writer;
  writer.begin(reinterpret_cast<uint8_t *>(ntb.data()), kNtbMax);
  for (unsigned i = 0; i < n; ++i) {
    CHECK(frame.size() <= writer.room());
    std::memcpy(ntb.data() + writer.offset(), frame.data(), frame.size());
    writer.add(unsigned(frame.size()));
  }
  ntb.resize(writer.finish(seq));
  return ntb;
}

size_t find(const DmaHal &h, char op, uint32_t off, size_t start = 0)
{
  for (size_t i = start; i < h.trace.size(); ++i)
    if (h.trace[i].op == op && h.trace[i].offset == off) return i;
  return h.trace.size();
}

void pipeline(unsigned smmu, bool requested, uint32_t line)
{
  Session s(smmu, requested, line);
  DmaHal &h = s.h;
  s.control(0, 5, 7, 0);
  s.control(0, 9, 1, 0);
  const auto params = s.control(0xa1, GET_NTB_PARAMETERS, 0, Session::comm, kNtbParametersBytes);
  CHECK(params.size() == kNtbParametersBytes && rd16(bytes(params) + 2) == 1);
  CHECK(rd32(bytes(params) + 4) == 65536 && rd32(bytes(params) + 16) == 65536);
  h.netRoom = 2 * kNtbMax;
  s.control(1, 11, 1, Session::comm + 1);
  CHECK(h.pending(kNetOutPhys) == 2);
  h.netRoom = kFrameQueueBytes;
  s.step();
  CHECK(s.g.netLinkUp() && h.pending(kNetOutPhys) == Layout::kNetSlots);
  CHECK(h.count(CMD_STARTTRANSFER, kNetOutPhys) == 1);
  CHECK(h.count(CMD_UPDATETRANSFER, kNetOutPhys) == Layout::kNetSlots - 1);

  constexpr unsigned fullDatagrams = 43, blocks = 3 * Layout::kNetSegments;
  for (unsigned seq = 0; seq < blocks; ++seq)
    for (unsigned frame = 0; frame < fullDatagrams; ++frame)
      h.netTx.emplace_back(kMaxFrame, char(1 + seq));

  h.trace.clear();
  s.step();
  CHECK(h.pending(kNetInPhys) == Layout::kNetSlots);
  CHECK(h.count(CMD_STARTTRANSFER, kNetInPhys) == 1 &&
        h.count(CMD_UPDATETRANSFER, kNetInPhys) == Layout::kNetSlots - 1);
  if (h.cached) {
    size_t next = 0;
    for (unsigned slot = 0; slot < Layout::kNetSlots; ++slot) {
      const auto first = find(h, 'C', Layout::netBuffer(kNetInPhys, slot), next);
      const auto dataFence = find(h, 'S', 0, first + 1);
      const auto trb = find(h, 'C', Layout::netTrb(kNetInPhys, slot), dataFence + 1);
      const auto trbFence = find(h, 'S', 0, trb + 1);
      const auto ownership = find(h, 'C', Layout::netTrb(kNetInPhys, slot), trbFence + 1);
      const auto ownedFence = find(h, 'S', 0, ownership + 1);
      const auto doorbell = find(h, 'M', depcmdBase(kNetInPhys) + 12, ownedFence + 1);
      CHECK(first < dataFence && dataFence < trb && trb < trbFence && trbFence < ownership &&
            ownership < ownedFence && ownedFence < doorbell && doorbell < h.trace.size());
      CHECK(!(h.trace[trb].value & TRB_HWO) && (h.trace[ownership].value & TRB_HWO));
      CHECK((h.trace[doorbell].value & 0xf) == (slot ? CMD_UPDATETRANSFER : CMD_STARTTRANSFER));
      next = doorbell + 1;
    }
  }

  for (unsigned seq = 0; seq < blocks; ++seq) {
    CHECK(h.pending(kNetInPhys) == std::min(Layout::kNetSlots, blocks - seq));
    bool zlp = true;
    const std::string out = h.complete(kNetInPhys, {}, &zlp);
    const std::string frame(kMaxFrame, char(1 + seq));
    CHECK(out.size() > 65000 && out.size() < kNtbMax && !zlp);
    CHECK(out == block(frame, fullDatagrams, uint16_t(seq)));
    const std::string inFrame(kMaxFrame, char(64 + seq));
    std::string in = block(inFrame, fullDatagrams, uint16_t(seq));
    // Exercise an exact 64 KiB USB receive with a representable NTB plus transport padding.
    in.resize(kNtbMax, '\0');
    const unsigned segment = seq % Layout::kNetSegments, event = h.evWrite;
    h.complete(kNetOutPhys, in);
    CHECK(h.pending(kNetOutPhys) == Layout::kNetSlots - 1);

    // Dispatch the IN and OUT completions in the same pass.
    h.trace.clear();
    s.step();
    CHECK(h.netRx.size() == (seq + 1) * fullDatagrams && h.netRx.back() == inFrame);
    CHECK(h.pending(kNetOutPhys) == Layout::kNetSlots);
    if (h.cached) {
      const uint32_t eventLine = event & ~(line - 1);
      const uint32_t buffer = Layout::netBuffer(kNetOutPhys, segment);
      const auto eventSync = find(h, 'I', eventLine);
      const auto trb = find(h, 'I', Layout::netTrb(kNetOutPhys, segment), eventSync + 1);
      const auto payload = find(h, 'I', buffer, trb + 1);
      const auto end = find(h, 'I', buffer + kNtbMax - line, payload + 1);
      const auto fence = find(h, 'S', 0, end + 1);
      const auto delivered = find(h, 'R', buffer + kNth16Bytes, fence + 1);
      const auto ack = find(h, 'M', GEVNTCOUNT, delivered + 1);
      CHECK(eventSync < trb && trb < payload && payload < end && end < fence && fence < delivered && delivered < ack &&
            ack < h.trace.size());
      CHECK(find(h, 'C', buffer) == h.trace.size());
    }
  }
  CHECK(!h.eps[kNetInPhys].active && h.eps[kNetInPhys].running && h.netTx.empty());
  CHECK(h.count(CMD_STARTTRANSFER, kNetInPhys) == 1 && h.count(CMD_STARTTRANSFER, kNetOutPhys) == 1);

  // The device can finish two short OUTs and advance to a third while
  // the worker has yet to reap the first one.
  const std::string shortFrame(81, 's');
  h.complete(kNetOutPhys, block(shortFrame, 1, 0));
  h.complete(kNetOutPhys, block(shortFrame, 1, 1));
  CHECK(h.pending(kNetOutPhys) == Layout::kNetSlots - 2);
  s.step();
  CHECK(h.pending(kNetOutPhys) == Layout::kNetSlots && h.netRx.size() == blocks * fullDatagrams + 2);
  CHECK(h.netRx.back() == shortFrame);

  // Force the next two events to straddle the device's circular event buffer.
  while (h.evWrite != Layout::kEventBytes - 4) {
    h.devEvent(DEVT_WAKEUP);
    s.step();
  }
  h.trace.clear();
  h.devEvent(DEVT_WAKEUP);
  h.devEvent(DEVT_WAKEUP);
  s.step();
  if (h.cached) {
    const auto last = find(h, 'I', Layout::kEventBytes - line);
    const auto first = find(h, 'I', 0, last + 1);
    CHECK(last < first && first < find(h, 'M', GEVNTCOUNT, first + 1));
  }

  const unsigned pipeIn = physOf(bulkEp(kPortPipe), true), pipeOut = physOf(bulkEp(kPortPipe), false);
  h.tx[kPortPipe] = std::string(512, 'p');
  s.step();
  bool zlp = false;
  CHECK(h.complete(pipeIn, {}, &zlp) == std::string(512, 'p') && zlp);
  h.complete(pipeOut, "pipe");
  s.step();
  CHECK(h.rx[kPortPipe] == "pipe");

  // A reset ends the empty IN resource as well as all posted OUT buffers.
  h.hostReset();
  s.step();
  for (unsigned phys : {kNetInPhys, kNetOutPhys}) {
    CHECK(!h.eps[phys].active && !h.eps[phys].running && h.count(CMD_ENDTRANSFER, phys) == 1);
    for (unsigned slot = 0; slot < Layout::kNetSegments; ++slot)
      CHECK(rd32(h.mem.data() + Layout::netTrb(phys, slot) + 12) == 0);
  }
  if (h.cached) CHECK(h.cleaned && h.invalidated && !h.wcBarriers);
  else CHECK(!h.cleaned && !h.invalidated && h.wcBarriers);
}

} // namespace

int main()
{
  layout();
  cacheRanges();
  pipeline(2, true, 64);
  pipeline(2, true, 128);
  pipeline(2, false, 64);  // piano-usb-cached-dma=0, verified identity bank
  pipeline(1, true, 64);   // identity setup fallback to bypass
  std::printf("DMA pipeline: %u checks (cache maintenance, 64 KiB NTBs, ring wrap and WC fallback)\n", checks);
}
