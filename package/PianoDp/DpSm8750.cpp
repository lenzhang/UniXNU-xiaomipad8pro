// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpSm8750.h"
#include "gpl-2.0-only/DpSoundLink.h"
#include "gpl-2.0-only/DpTransport.h"
#include "DpuSurvey.h"
#include "UsbHostSurvey.h"

namespace pianodp {
namespace {

using namespace pianohw;
using namespace pianousbhost;

constexpr uint64_t kPhyGdsc = kGcc + kGccUsb3PhyGdsc;
constexpr uint64_t kPhyAux = kGcc + kGccUsb3PhyAux, kPhyComAux = kGcc + kGccUsb3PhyComAux;
constexpr uint64_t kUsbPhyBcr = kGcc + 0x50000, kComboBcr = kGcc + 0x50008;
constexpr uint64_t kDisp = pianodpu::kDispCc;
constexpr uint32_t kRcgMask = 0x371f; // dual-edge mode, source and HID divider
constexpr uint32_t kRcgXo = 1, kRcgDpLink = 0x101; // TCXO and DP0 PHY link clock, both /1

constexpr uint32_t bit(DpResource r) { return 1u << unsigned(r); }
bool matches(uint32_t word, uint32_t mask, uint32_t value) { return word != UINT32_MAX && (word & mask) == value; }
bool clockOn(uint32_t word) { return matches(word, kCbcrClkOff | kCbcrClkEnable, kCbcrClkEnable); }
bool clockOff(uint32_t word) { return matches(word, kCbcrClkOff | kCbcrClkEnable, kCbcrClkOff); }
bool dpBranch(uint64_t reg)
{
  return reg == kDisp + kCcDpAux || reg == kDisp + kCcDpLink || reg == kDisp + kCcDpLinkIntf || reg == kDisp + kCcDpPixel0;
}

} // namespace

DpComboOps DpSm8750::ops()
{
  return {
    {this, [](void *p, uint64_t reg) {
       auto &s = *static_cast<DpSm8750 *>(p);
       return s.accessible(reg) ? s.read(reg) : UINT32_MAX;
     }, [](void *p, uint64_t reg, uint32_t val) {
       auto &s = *static_cast<DpSm8750 *>(p);
       if (s.accessible(reg)) s.write(reg, val);
     }, [](void *p, unsigned us) { static_cast<DpSm8750 *>(p)->delay(us); }},
    [](void *p, bool on, uint8_t lanes, bool reversed) {
      auto &s = *static_cast<DpSm8750 *>(p);
      return s.io_.phy(s.io_.mmio.context, on, lanes, reversed);
    },
    [](void *p) { return static_cast<DpSm8750 *>(p)->qmpOn(); },
    [](void *p, DpResource r, uint32_t hz) { return static_cast<DpSm8750 *>(p)->acquire(r, hz); },
    [](void *p, DpResource r) { return static_cast<DpSm8750 *>(p)->ready(r); },
    [](void *p, DpResource r) { return static_cast<DpSm8750 *>(p)->release(r); },
  };
}

bool DpSm8750::wait(uint64_t reg, uint32_t mask, uint32_t value, unsigned attempts) const
{
  for (unsigned i = 0; i != attempts; ++i) {
    if (matches(read(reg), mask, value)) return true;
    delay(10);
  }
  return false;
}

bool DpSm8750::updateRcg(uint64_t cmd) const
{
  const uint32_t word = read(cmd);
  if (word == UINT32_MAX) return false;
  write(cmd, word | 1);
  return wait(cmd, 1, 0);
}

bool DpSm8750::set(Journal &journal, uint64_t reg, uint32_t mask, uint32_t value, uint64_t rcg)
{
  if (journal.count == sizeof journal.changes / sizeof journal.changes[0]) return false;
  const uint32_t current = read(reg);
  const bool changed = current != UINT32_MAX && (current & mask) != value;
  if (changed) {
    journal.changes[journal.count++] = {reg, mask, current & mask, rcg};
    write(reg, (current & ~mask) | value);
  }
  return current != UINT32_MAX && (!rcg || !changed || updateRcg(rcg)) && matches(read(reg), mask, value);
}

bool DpSm8750::restore(Journal &journal)
{
  while (journal.count) {
    const Change &c = journal.changes[journal.count - 1];
    if (c.reg >= kDpAhb && c.reg < kDpAhb + kDpAhbBytes && !auxClocked()) return false;
    const uint32_t current = read(c.reg);
    if (current != UINT32_MAX && (current & c.mask) != c.saved) write(c.reg, (current & ~c.mask) | c.saved);
    const bool ok = matches(read(c.reg), c.mask, c.saved) && (!c.rcg || updateRcg(c.rcg));
    if (!ok) return false;
    // The branch must actually halt before restoring its RCG or removing PHY power.
    if (dpBranch(c.reg) && !wait(c.reg, kCbcrClkOff, kCbcrClkOff)) return false;
    --journal.count;
  }
  return true;
}

bool DpSm8750::qmpOn() const
{
  return matches(read(kPhyGdsc), kGdscPwrOn | kGdscSwCollapse, kGdscPwrOn) &&
         clockOn(read(kPhyAux)) && clockOn(read(kPhyComAux)) &&
         matches(read(kTcsrUsb3ClkRef), 1, 1) &&
         matches(read(kUsbPhyBcr), 1, 0) && matches(read(kComboBcr), 1, 0);
}

bool DpSm8750::dispBusOn() const
{
  const uint32_t ahb = read(kGcc + pianodpu::kGccDispAhb);
  return clockOn(ahb) || pianodpu::branchHwGated(ahb);
}

bool DpSm8750::dispOn() const
{
  return matches(read(kDisp + pianodpu::kCcMdssGdsc), kGdscPwrOn | kGdscSwCollapse, kGdscPwrOn) &&
         clockOn(read(kDisp + pianodpu::kCcAhb));
}

bool DpSm8750::auxClocked() const
{
  return dispOn() && clockOn(read(kDisp + kCcDpAux));
}

bool DpSm8750::linkClocked() const
{
  return auxClocked() && clockOn(read(kDisp + kCcDpLink)) && clockOn(read(kDisp + kCcDpLinkIntf));
}

bool DpSm8750::pulseDpReset(Journal &j, uint64_t reg, uint32_t mask)
{
  const unsigned count = j.count;
  if (!auxClocked() || !matches(read(reg), mask, 0) ||
      !set(j, reg, mask, mask) || j.count == count) return false;
  delay(1000);
  if (!auxClocked()) return false;
  const uint32_t asserted = read(reg);
  if (asserted == UINT32_MAX) return false;
  write(reg, asserted & ~mask);
  if (!matches(read(reg), mask, 0)) return false;
  --j.count;
  return true;
}

bool DpSm8750::auxClocks(Journal &j)
{
  if (!dispOn()) return false;
  constexpr uint32_t exclusive[] = {kCcDpAux, kCcDpLink, kCcDpLinkIntf, kCcDpRouterLinkIntf, kCcDpCrypto, kCcDpPixel0, kCcDpPixel1};
  for (uint32_t offset : exclusive)
    if (!clockOff(read(kDisp + offset))) return false;

  mmcxAttempted_ = true;
  if (!io_.voteMmcx(io_.mmio.context, true) ||
      !dispOn() ||
      !set(j, kDisp + kCcDpAuxRcg + 4, kRcgMask, kRcgXo, kDisp + kCcDpAuxRcg) ||
      !set(j, kDisp + kCcDpAux, 1, 1) || !wait(kDisp + kCcDpAux, kCbcrClkOff, 0)) return false;

  if (!pulseDpReset(j, kDpAhb + kAhbSwReset, 1)) return false;
  const uint32_t version = read(kDpAhb + kAhbHwVersion);
  return version != UINT32_MAX && version && pulseDpReset(j, kDpAhb + kAhbPhyCtrl, 5);
}

bool DpSm8750::linkClocks(Journal &j, uint32_t hz)
{
  if (!ready(DpResource::AuxClocks) || (hz != 162000000 && hz != 270000000 && hz != 540000000)) return false;
  return set(j, kDisp + kCcDpLinkRcg + 4, kRcgMask, kRcgDpLink, kDisp + kCcDpLinkRcg) &&
         set(j, kDisp + kCcDpLink, 1, 1) && set(j, kDisp + kCcDpLinkIntf, 1, 1);
}

bool DpSm8750::startStream(DpLink link, uint32_t pixelHz, const DpMsaTu &msa, const StreamPlan &plan)
{
  if (pixelHz > UINT32_MAX / 2 || !plan.matches(link, pixelHz * 2, msa.hActive, msa.hTotal)) return false;
  const auto clock = pixelClock(link, pixelHz);
  const auto &tu = plan.tu;
  const uint64_t rcg = kDisp + kCcDpPixel0Rcg, branch = kDisp + kCcDpPixel0;
  if (!clock.cfg || !tu.tu || pixelUpdate_ || !ready(DpResource::LinkClocks) ||
      !clockOff(read(branch)) || !wait(rcg, 1, 0))
    return false;
  pixelUpdate_ = true;
  if (!set(pixel_, rcg + kRcgM, 0xffff, clock.m) || !set(pixel_, rcg + kRcgN, 0xffff, clock.n) ||
      !set(pixel_, rcg + kRcgD, 0xffff, clock.d) || !set(pixel_, rcg + kRcgCfg, kRcgMask, clock.cfg) ||
      !updateRcg(rcg) || !set(pixel_, branch, 1, 1) || !wait(branch, kCbcrClkOff, 0))
    return false;

  // INTF_0 supplies timing. P0 is in wide bus with its own TPG and
  // standalone timing engine idle. MSA still describes the full raster.
  if (!matches(read(kDpP0 + kP0BistEnable), 1, 0) ||
      !matches(read(kDpP0 + kP0TimingEngineEn), 1, 0) ||
      !set(stream_, kDpP0 + kP0IntfConfig, 1u << 4, 1u << 4))
    return false;
  const uint32_t version = read(kDpAhb + kAhbHwVersion);
  if (!version || version == UINT32_MAX) return false;
  const auto pair = [](uint32_t h, uint32_t v) { return v << 16 | h; };
  const uint32_t sync = pair(msa.hSyncWidth | (uint32_t(!msa.hSyncPositive) << 15),
                             msa.vSyncWidth | (uint32_t(!msa.vSyncPositive) << 15));
  return set(stream_, kDpLink + kLinkMainlinkCtrl, 3u << 23, (version >= 0x10020000 ? 3u : 1u) << 23) &&
         set(stream_, kDpLink + kLinkConfigCtrl, 1, 1) &&
         set(stream_, kDpLink + kLinkMvid, UINT32_MAX, plan.mn.m) &&
         set(stream_, kDpLink + kLinkNvid, UINT32_MAX, plan.mn.n) &&
         set(stream_, kDpLink + kLinkTotalHorVer, UINT32_MAX, pair(msa.hTotal, msa.vTotal)) &&
         set(stream_, kDpLink + kLinkStartHorVer, UINT32_MAX, pair(msa.hStart, msa.vStart)) &&
         set(stream_, kDpLink + kLinkSyncWidth, UINT32_MAX, sync) &&
         set(stream_, kDpLink + kLinkActiveHorVer, UINT32_MAX, pair(msa.hActive, msa.vActive)) &&
         set(stream_, kDpLink + kLinkMisc, 0xffff, pair(msa.misc0 | 1u | uint32_t(msa.misc1) << 8, 0)) &&
         set(stream_, kDpLink + kLinkTuBoundary, UINT32_MAX, tu.validBoundary) &&
         set(stream_, kDpLink + kLinkTuModeration, UINT32_MAX, tu.validBoundary2) &&
         set(stream_, kDpLink + kLinkTu, UINT32_MAX, tu.tu);
}

bool DpSm8750::readStreamSource(DpStreamSourceObs &out) const
{
  out = {};
  const uint64_t rcg = kDisp + kCcDpPixel0Rcg;
  out.pixBranch = read(kDisp + kCcDpPixel0);
  out.pixRcgCmd = read(rcg + kRcgCmd);
  out.pixRcgCfg = read(rcg + kRcgCfg);
  out.pixRcgM = read(rcg + kRcgM);
  out.pixRcgN = read(rcg + kRcgN);
  out.pixRcgD = read(rcg + kRcgD);
  out.p0IntfConfig = read(kDpP0 + kP0IntfConfig);
  out.p0Bist = read(kDpP0 + kP0BistEnable);
  out.p0TimingEn = read(kDpP0 + kP0TimingEngineEn);
  out.hwVersion = read(kDpAhb + kAhbHwVersion);
  out.mainlinkCtrl = read(kDpLink + kLinkMainlinkCtrl);
  out.stateCtrl = read(kDpLink + kLinkStateCtrl);
  out.configCtrl = read(kDpLink + kLinkConfigCtrl);
  out.laneMap = read(kDpLink + kLinkLaneMap);
  out.mainlinkReady = read(kDpLink + kLinkMainlinkReady);
  out.intrStatus2 = read(kDpAhb + kAhbIntrStatus2);
  out.mvid = read(kDpLink + kLinkMvid);
  out.nvid = read(kDpLink + kLinkNvid);
  out.msaTotal = read(kDpLink + kLinkTotalHorVer);
  out.msaStart = read(kDpLink + kLinkStartHorVer);
  out.msaSync = read(kDpLink + kLinkSyncWidth);
  out.msaActive = read(kDpLink + kLinkActiveHorVer);
  out.msaMisc = read(kDpLink + kLinkMisc);
  out.tuSize = read(kDpLink + kLinkTu);
  out.tuBoundary = read(kDpLink + kLinkTuBoundary);
  out.tuModeration = read(kDpLink + kLinkTuModeration);
  return true;
}

bool DpSm8750::stopStream()
{
  if (!pixelUpdate_) return true;
  const uint64_t rcg = kDisp + kCcDpPixel0Rcg;
  if (!ready(DpResource::LinkClocks) || !wait(rcg, 1, 0) || !restore(stream_) ||
      !restore(pixel_) || !updateRcg(rcg))
    return false;
  pixelUpdate_ = false;
  return true;
}

uint32_t DpSm8750::LinkBlock::read(uint32_t off) const { return board.read(kDpLink + off); }
void DpSm8750::LinkBlock::write(uint32_t off, uint32_t value) const { board.write(kDpLink + off, value); }

bool DpSm8750::soundOn(DpLink link)
{
  LinkBlock io{*this};
  return pixelUpdate_ && sm8750dp::dpSoundOn(io, link.rateKhz, link.lanes);
}

bool DpSm8750::soundOff()
{
  LinkBlock io{*this};
  return sm8750dp::dpSoundOff(io);
}

bool DpSm8750::acquire(DpResource r, uint32_t hz)
{
  auto &j = journals_[unsigned(r)];
  bool ok = false;
  switch (r) {
    case DpResource::AuxClocks: ok = auxClocks(j); break;
    case DpResource::LinkClocks: ok = linkClocks(j, hz); break;
    case DpResource::Count: return false;
  }
  if (ok) enabled_ |= bit(r);
  return ok;
}

bool DpSm8750::ready(DpResource r) const
{
  if (!(enabled_ & bit(r))) return false;
  switch (r) {
    case DpResource::AuxClocks:
      return auxClocked();
    case DpResource::LinkClocks:
      return linkClocked();
    case DpResource::Count: return false;
  }
  return false;
}

bool DpSm8750::release(DpResource r)
{
  auto &j = journals_[unsigned(r)];
  if (r == DpResource::LinkClocks && pixelUpdate_) return false;
  if (j.count && !dispOn()) return false;
  if (!restore(j)) return false;
  if (r == DpResource::AuxClocks && mmcxAttempted_) {
    if (!io_.voteMmcx(io_.mmio.context, false)) return false;
    mmcxAttempted_ = false;
  }
  enabled_ &= ~bit(r);
  return true;
}

bool DpSm8750::accessible(uint64_t address) const
{
  if (address >= kQmp && address < kQmp + kQmpBytes) return qmpOn();
  if ((address >= kDpAhb && address < kDpAhb + kDpAhbBytes) ||
      (address >= kDpAux && address < kDpAux + kDpAuxBytes)) return ready(DpResource::AuxClocks);
  if (address >= kDpLink && address < kDpLink + kDpLinkBytes) return ready(DpResource::LinkClocks);
  return false;
}

bool DpSm8750::clocked(uint64_t address) const
{
  const auto in = [address](uint64_t base, uint32_t bytes) { return address >= base && address - base < bytes; };
  if (in(kDisp, 0x20000)) return dispBusOn();
  if (in(kQmp, kQmpBytes)) return qmpOn();
  if (in(kDpP0, kDpP0Bytes)) return linkClocked() && clockOn(read(kDisp + kCcDpPixel0));
  if (in(kDpLink, kDpLinkBytes) || address == kDpAhb + kAhbIntrStatus2) return linkClocked();
  if (in(kDpAhb, kDpAhbBytes) || in(kDpAux, kDpAuxBytes)) return auxClocked();
  return true;
}

} // namespace pianodp
