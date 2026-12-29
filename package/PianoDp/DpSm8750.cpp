// SPDX-License-Identifier: GPL-2.0-or-later
// Stream start, PPS and FEC registers adapted from yzddmr6/onepluspad-2pro-macos drivers/soc/dp/DpSource.h (commits eb17a7c0,
// 94d3ce3d, c23b2ad1, GPL-2.0-only); see package/PianoDp/UPSTREAM.dp-dsc-5k-minrate-1228.
#include "DpSm8750.h"
#include "gpl-2.0-only/DpDsc.h"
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
    [](void *p, bool turbo) { return static_cast<DpSm8750 *>(p)->pllRail(turbo); },
    [](void *p, bool on) { return static_cast<DpSm8750 *>(p)->setFec(on); },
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
  if (!ready(DpResource::AuxClocks) || (hz != 162000000 && hz != 270000000 && hz != 540000000 && hz != 810000000)) return false;
  return set(j, kDisp + kCcDpLinkRcg + 4, kRcgMask, kRcgDpLink, kDisp + kCcDpLinkRcg) &&
         set(j, kDisp + kCcDpLink, 1, 1) && set(j, kDisp + kCcDpLinkIntf, 1, 1);
}

bool DpSm8750::startStream(const StreamPlan &plan)
{
  const auto clock = pixelClock(plan.clock.m, plan.clock.n);
  const auto &tu = plan.tu;
  const auto &h = plan.mode.horizontal, &v = plan.mode.vertical;
  const uint64_t rcg = kDisp + kCcDpPixel0Rcg, branch = kDisp + kCcDpPixel0;
  if (!clock.cfg || pixelUpdate_ || !ready(DpResource::LinkClocks) || !clockOff(read(branch)) || !wait(rcg, 1, 0))
    return false;
  pixelUpdate_ = true;
  if (!set(pixel_, rcg + kRcgM, 0xffff, clock.m) || !set(pixel_, rcg + kRcgN, 0xffff, clock.n) ||
      !set(pixel_, rcg + kRcgD, 0xffff, clock.d) || !set(pixel_, rcg + kRcgCfg, kRcgMask, clock.cfg) ||
      !updateRcg(rcg) || !set(pixel_, branch, 1, 1) || !wait(branch, kCbcrClkOff, 0))
    return false;

  // INTF_0 supplies the timing, two pixels a clock (the pixel RCG runs at half the raster's rate); P0's TPG and own timing
  // engine are idle, the controller's wide bus on.
  if (!matches(read(kDpP0 + kP0BistEnable), 1, 0) ||
      !matches(read(kDpP0 + kP0TimingEngineEn), 1, 0) ||
      !set(stream_, kDpP0 + kP0IntfConfig, kP0WideBus, kP0WideBus) ||
      (!plan.dsc.slices && !set(stream_, kDpP0 + kP0DscDto, UINT32_MAX, 0)))
    return false;
  const uint32_t version = read(kDpAhb + kAhbHwVersion);
  if (!version || version == UINT32_MAX) return false;
  const auto pair = [](uint32_t h, uint32_t v) { return v << 16 | h; };
  const uint32_t sync = pair(h.syncWidth | (uint32_t(!h.positiveSync) << 15), v.syncWidth | (uint32_t(!v.positiveSync) << 15));
  if (!set(stream_, kDpLink + kLinkMainlinkCtrl, 3u << 23, (version >= 0x10020000 ? 3u : 1u) << 23) ||
      !set(stream_, kDpLink + kLinkConfigCtrl, 1, 1) ||
      !set(stream_, kDpLink + kLinkMvid, UINT32_MAX, plan.mn.m) ||
      !set(stream_, kDpLink + kLinkNvid, UINT32_MAX, plan.mn.n) ||
      !set(stream_, kDpLink + kLinkTotalHorVer, UINT32_MAX, pair(h.total, v.total)) ||
      !set(stream_, kDpLink + kLinkStartHorVer, UINT32_MAX, pair(h.syncWidth + h.backPorch, v.syncWidth + v.backPorch)) ||
      !set(stream_, kDpLink + kLinkSyncWidth, UINT32_MAX, sync) ||
      !set(stream_, kDpLink + kLinkActiveHorVer, UINT32_MAX, pair(h.active, v.active)) ||
      !set(stream_, kDpLink + kLinkMisc, 0xffff, 0x21))
    return false;
  if (plan.dsc.slices && !writeCompression(plan)) return false;
  return set(stream_, kDpLink + kLinkTuBoundary, UINT32_MAX, tu.validBoundary) &&
         set(stream_, kDpLink + kLinkTuModeration, UINT32_MAX, tu.validBoundary2) &&
         set(stream_, kDpLink + kLinkTu, UINT32_MAX, tu.tu);
}

// Qualcomm's msm/dp/dp_catalog.c dp_catalog_panel_config_ctrl, _config_dto, _dsc_cfg and _pps_flush.
bool DpSm8750::writeCompression(const StreamPlan &plan)
{
  const auto &dsc = plan.dsc;
  const uint32_t asyncFifo = (read(kDpLink + kLinkMainlinkCtrl) >> 8) & 1;
  if (!set(stream_, kDpP0 + kP0AsyncFifo, UINT32_MAX, asyncFifo) ||
      !set(stream_, kDpP0 + kP0TimingEngineEn, kP0CompressedTiming, kP0CompressedTiming) ||
      !set(stream_, kDpP0 + kP0DscDtoCount, UINT32_MAX, dsc.lineClocks() - 1) ||
      !set(stream_, kDpP0 + kP0DscDto, UINT32_MAX, 3u << 16 | 1u << 8 | 1u << 3 | 1))
    return false;
  uint8_t pps[sm8750dp::kDpPpsBytes];
  sm8750dp::dpDscPps(dsc, pps);
  if (!set(stream_, kDpLink + kLinkPpsHeader, UINT32_MAX, 0x7f1000) ||
      !set(stream_, kDpLink + kLinkPpsParity, UINT32_MAX, 0xa22300))
    return false;
  const auto wordParity = [](uint32_t word) {
    unsigned x0 = 0, x1 = 0;
    for (unsigned shift = 0; shift < 32; shift += 4) {
      const unsigned c = (word >> shift & 15) ^ x1, top = c >> 3;
      x1 = x0 ^ ((c ^ c << 1 ^ top * 3) & 15);
      x0 = (c << 1 & 15) ^ top * 3;
    }
    return uint8_t(x1 | x0 << 4);
  };
  uint32_t parity = 0;
  for (uint32_t i = 0; i < sm8750dp::kDpPpsBytes; i += 4) {
    const uint32_t word = pps[i] | uint32_t(pps[i + 1]) << 8 | uint32_t(pps[i + 2]) << 16 | uint32_t(pps[i + 3]) << 24;
    if (!set(stream_, kDpLink + kLinkPps + i, UINT32_MAX, word)) return false;
    parity |= uint32_t(wordParity(word)) << (i / 4 % 4 * 8);
    if (i / 4 % 4 != 3 && i + 4 != sm8750dp::kDpPpsBytes) continue;
    if (!set(stream_, kDpLink + kLinkPpsParity + 4 + i / 16 * 4, UINT32_MAX, parity)) return false;
    parity = 0;
  }
  const uint32_t odd = dsc.width % 3;   // the line's bytes past whole pixels
  if (!set(stream_, kDpLink + kLinkCompressionCtrl, UINT32_MAX,
           uint32_t(dsc.sliceWidth) << 16 | 10u << 10 | (dsc.slices - 1u) << 5 | (odd ? 3 - odd : 0) << 3 | 1) ||
      !set(stream_, kDpLink + kLinkFlush, 0x5, 1) ||
      !set(stream_, kDpLink + kLinkLevels, 0x1f, sm8750dp::dpSoundLevel(plan.link.lanes)))
    return false;
  return true;
}

bool DpSm8750::pllRail(bool turbo)
{
  return !io_.voteMx || io_.voteMx(io_.mmio.context, turbo);
}

bool DpSm8750::setFec(bool on)
{
  if (!pixelUpdate_ || !ready(DpResource::LinkClocks)) return false;
  return set(stream_, kDpLink + kLinkMainlinkCtrl, kMainlinkFec, on ? kMainlinkFec : 0);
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
  if (r == DpResource::LinkClocks && linkClocked()) {
    // msm/dp dp_ctrl.c (msm_dp_ctrl_off_link, line 2319): REG_DP_SW_RESET needs the DP link clocks
    // running so the link-clock domain resets before ctrl_link and ctrl_link_iface halt.
    const uint32_t auxCtrl = read(kDpAux + kAuxCtrl);
    const bool preserveAux = auxCtrl != UINT32_MAX && (auxCtrl & 1u);
    const uint32_t auxTimeout = preserveAux ? read(kDpAux + kAuxTimeoutCount) : 0;
    const uint32_t auxLimits = preserveAux ? read(kDpAux + kAuxLimits) : 0;
    const uint32_t auxIrq = preserveAux ? read(kDpAhb + kAhbIntrStatus) : 0;
    if (!pulseDpReset(j, kDpAhb + kAhbSwReset, 1)) return false;
    if (preserveAux) {
      if (auxTimeout != UINT32_MAX) write(kDpAux + kAuxTimeoutCount, auxTimeout);
      if (auxLimits != UINT32_MAX) write(kDpAux + kAuxLimits, auxLimits);
      write(kDpAux + kAuxCtrl, auxCtrl);
      if (auxIrq != UINT32_MAX) write(kDpAhb + kAhbIntrStatus, auxIrq & 0x24924924u);
    }
  }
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
