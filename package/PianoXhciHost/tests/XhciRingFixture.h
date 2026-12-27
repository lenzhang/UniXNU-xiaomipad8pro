// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic command and event rings for the offline DMA and retirement model.
#pragma once
#include "XhciHost.h"

namespace xhcitest {
using namespace pianousbhost;

// A 64-bit register as two 32-bit stores, the high half first (Linux's write-64-hi-lo-quirk, which every DWC3 host gets; SUN saw
// the same order in Xiaomi's stock kernel).
template <class Hal> void wr64(Hal &h, uint64_t pa, uint64_t v)
{
  h.wr(pa + 4, uint32_t(v >> 32));
  h.wr(pa, uint32_t(v));
}

// The DMA region: DCBAA, command ring, event ring segment, ERST, scratchpad array, scratchpad pages (offsets; 64 KiB aligned
// region, so nothing below 0x10000 crosses a 64 KiB boundary and every scratchpad page is page aligned).
struct RingLayout {
  uint32_t dcbaa = 0x0000, cmd = 0x1000, evt = 0x2000, erst = 0x3000, spArray = 0x3040, spPages = 0x4000;
  uint32_t cmdTrbs = 64, evtTrbs = 256;   // 1 KiB and 4 KiB
  uint32_t slots = 0, scratchpads = 0, bytes = 0;
  const char *error = nullptr;
};
constexpr uint32_t kMaxScratchpads = 256;   // the array's room (0x3040..0x3840)
constexpr uint32_t kRegionAlign = 0x10000;
// HCSPARAMS1 7:0 the device slots, HCSPARAMS2 25:21 and 31:27 the scratchpad buffers, high part first.
inline uint32_t hcsSlots(uint32_t hcs1) { return hcs1 & 0xffu; }
inline uint32_t hcsScratchpads(uint32_t hcs2) { return ((hcs2 >> 21) & 0x1fu) << 5 | ((hcs2 >> 27) & 0x1fu); }
inline uint64_t doorbells(const Xhci &x) { return kXhci + x.dbOff; }
inline RingLayout ringLayout(const Xhci &x, unsigned wantSlots)
{
  RingLayout l;
  if (!x.sane) {
    l.error = "the capability words are not an xHCI's";
    return l;
  }
  l.slots = hcsSlots(x.cap[1]) < wantSlots ? hcsSlots(x.cap[1]) : wantSlots;
  if (!l.slots) {
    l.error = "the xHCI has no device slots";
    return l;
  }
  l.scratchpads = hcsScratchpads(x.cap[2]);
  if (l.scratchpads > kMaxScratchpads) {
    l.error = "the xHCI asks for more scratchpad buffers than the region holds";
    return l;
  }
  l.bytes = l.spPages + l.scratchpads * 0x1000;
  return l;
}

struct Rings {
  RingLayout l;
  uint64_t bus = 0;
  unsigned cmdEnq = 0, evtDeq = 0;
  bool cmdCycle = true, evtCycle = true;
};

struct InitResult {
  bool ok = false;
  const char *why = "";
  uint32_t pageSize = 0, config = 0, usbsts = 0;
  uint64_t dcbaap = 0, crcr = 0, erstba = 0, erdp = 0;   // read back (CRCR's pointer reads as 0 by the specification)
  unsigned stores = 0;
};
// The data structures and the registers that point at them, the controller halted after HCRST. No interrupt is enabled.
template <class Hal> InitResult xhciInit(Hal &h, const Xhci &x, Rings &r)
{
  InitResult res;
  const XhciAt at = xhciAt(x);
  const RingLayout &l = r.l;
  res.pageSize = h.rd(at.op + kOpPageSize);
  if (!(res.pageSize & 1u)) {
    res.why = "the xHCI does not offer 4 KiB pages";
    return res;
  }
  if (l.error || !l.bytes || (r.bus & (kRegionAlign - 1))) {
    res.why = l.error ? l.error : "the DMA region is not 64 KiB aligned";
    return res;
  }
  for (uint32_t off = 0; off < l.spPages; off += 4) h.memWr(off, 0);
  for (uint32_t i = 0; i < l.scratchpads; ++i) {
    const uint64_t page = r.bus + l.spPages + uint64_t(i) * 0x1000;
    h.memWr(l.spArray + 8 * i, uint32_t(page));
    h.memWr(l.spArray + 8 * i + 4, uint32_t(page >> 32));
  }
  if (l.scratchpads) {
    h.memWr(l.dcbaa, uint32_t(r.bus + l.spArray));
    h.memWr(l.dcbaa + 4, uint32_t((r.bus + l.spArray) >> 32));
  }
  // The command ring's link TRB back to its start, toggle cycle; its cycle bit is given when the producer reaches it.
  const uint32_t link = l.cmd + 16 * (l.cmdTrbs - 1);
  h.memWr(link, uint32_t(r.bus + l.cmd));
  h.memWr(link + 4, uint32_t((r.bus + l.cmd) >> 32));
  h.memWr(link + 8, 0);
  h.memWr(link + 12, trbTypeField(kTrbLink) | kTrbToggle);
  // One event ring segment.
  h.memWr(l.erst, uint32_t(r.bus + l.evt));
  h.memWr(l.erst + 4, uint32_t((r.bus + l.evt) >> 32));
  h.memWr(l.erst + 8, l.evtTrbs);
  h.memWr(l.erst + 12, 0);
  h.memBarrier();
  r.cmdEnq = r.evtDeq = 0;
  r.cmdCycle = r.evtCycle = true;
  auto wr = [&](uint64_t pa, uint32_t v) {
    h.wr(pa, v);
    ++res.stores;
  };
  wr(at.op + kOpConfig, (h.rd(at.op + kOpConfig) & ~0xffu) | l.slots);
  wr64(h, at.op + kOpDcbaap, r.bus + l.dcbaa);
  wr64(h, at.op + kOpCrcr, (r.bus + l.cmd) | kCrcrRcs);
  const uint64_t ir = at.rt + kRtIr0;
  wr(ir + kIrIman, kImanIp);   // a pending flag cleared, IE off
  wr(ir + kIrErstsz, 1);
  wr64(h, ir + kIrErdp, r.bus + l.evt);
  wr64(h, ir + kIrErstba, r.bus + l.erst);
  res.stores += 8;   // the four 64-bit registers' halves
  res.config = h.rd(at.op + kOpConfig);
  res.dcbaap = rd64(h, at.op + kOpDcbaap);
  res.crcr = rd64(h, at.op + kOpCrcr);
  res.erstba = rd64(h, ir + kIrErstba);
  res.erdp = rd64(h, ir + kIrErdp);
  res.usbsts = h.rd(at.op + kOpUsbSts);
  if ((res.config & 0xffu) != l.slots || res.dcbaap != r.bus + l.dcbaa || (res.erstba & ~0x3full) != r.bus + l.erst) {
    res.why = "the xHCI does not read back CONFIG/DCBAAP/ERSTBA as written";
    return res;
  }
  res.ok = true;
  return res;
}

struct RunResult {
  bool ok = false;
  const char *why = "";
  uint32_t usbcmd = 0, usbsts = 0, waitedUs = 0;
};
// RS = 1 (no INTE: polled), HCHalted clear within 100 ms, no HSE/HCE.
template <class Hal> RunResult xhciRun(Hal &h, const Xhci &x)
{
  RunResult r;
  const XhciAt at = xhciAt(x);
  h.wr(at.op + kOpUsbCmd, (h.rd(at.op + kOpUsbCmd) & ~kUsbCmdInte) | kUsbCmdRun);
  const bool running = waitBits(h, at.op + kOpUsbSts, kUsbStsHalted, 0, 100000, 100, &r.waitedUs);
  r.usbcmd = h.rd(at.op + kOpUsbCmd);
  r.usbsts = h.rd(at.op + kOpUsbSts);
  if (!running) r.why = "USBSTS.HCHalted stays set after RS";
  else if (r.usbsts & kUsbStsHce) r.why = "USBSTS.HCE: host controller error";
  else if (r.usbsts & kUsbStsHse) r.why = "USBSTS.HSE: host system error (a DMA the bus refused: SMMU?)";
  else r.ok = true;
  return r;
}

// One command TRB on the ring (control word with the cycle bit stored last), then doorbell 0. Returns its offset in the region.
template <class Hal> uint32_t submitCommand(Hal &h, const Xhci &x, Rings &r, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t control)
{
  const RingLayout &l = r.l;
  const uint32_t off = l.cmd + 16 * r.cmdEnq;
  h.memWr(off, d0);
  h.memWr(off + 4, d1);
  h.memWr(off + 8, d2);
  h.memBarrier();
  h.memWr(off + 12, (control & ~kTrbCycle) | (r.cmdCycle ? kTrbCycle : 0));
  if (++r.cmdEnq == l.cmdTrbs - 1) {   // the link: it gets the producer's cycle, the producer toggles
    const uint32_t link = l.cmd + 16 * (l.cmdTrbs - 1) + 12;
    h.memWr(link, trbTypeField(kTrbLink) | kTrbToggle | (r.cmdCycle ? kTrbCycle : 0));
    r.cmdEnq = 0;
    r.cmdCycle = !r.cmdCycle;
  }
  h.memBarrier();
  h.wr(doorbells(x), 0);   // doorbell 0, target 0: the command ring
  return off;
}

struct Event {
  uint32_t d[4] = {};
  uint32_t type() const { return trbType(d[3]); }
  uint32_t code() const { return trbCompletion(d[2]); }
  uint64_t pointer() const { return uint64_t(d[0]) | uint64_t(d[1]) << 32; }
  uint32_t port() const { return d[0] >> 24; }   // port status change
  uint32_t slot() const { return d[3] >> 24; }   // command completion
};
// The next event if the controller has produced one (its cycle bit is the consumer's), advancing the dequeue index.
template <class Hal> bool nextEvent(Hal &h, Rings &r, Event &e)
{
  const RingLayout &l = r.l;
  const uint32_t off = l.evt + 16 * r.evtDeq;
  const uint32_t control = h.memRd(off + 12);
  if (((control & kTrbCycle) != 0) != r.evtCycle) return false;
  h.memBarrier();
  e.d[0] = h.memRd(off);
  e.d[1] = h.memRd(off + 4);
  e.d[2] = h.memRd(off + 8);
  e.d[3] = control;
  if (++r.evtDeq == l.evtTrbs) {
    r.evtDeq = 0;
    r.evtCycle = !r.evtCycle;
  }
  return true;
}
// ERDP to the consumer's position, EHB cleared (write-1).
template <class Hal> void ackEvents(Hal &h, const Xhci &x, const Rings &r)
{
  wr64(h, xhciAt(x).rt + kRtIr0 + kIrErdp, (r.bus + r.l.evt + 16 * r.evtDeq) | kErdpEhb);
}

}  // namespace xhcitest
