// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../QmpPhy.h"

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace pianousbhost::test {

using namespace pianohw;
using Journal = std::vector<std::pair<uint64_t, uint32_t>>;

// GCC + TCSR + QSCRATCH + the QMP window. glueOn: the five clocks of the core (USB30 GDSC, master, sleep, cfg_noc, aggre AXI).
// phyOn: the USB3 PHY GDSC and its aux/com_aux branches. lockAfterUs: the PHYSTATUS bit clears after this much simulated time
// past the PCS start (0: never).
struct QmpModel {
  bool glue = true;   // all five core clocks on
  int dropGlueAfterStores = -1;
  int dropPhyAfterStores = -1;   // the com_aux branch goes off after this many stores (the PHY's own gate drops, the glue holds)
  bool phyGdsc = false, aux = false, comAux = false, pipe = false, ref = false;
  uint32_t pipeMux = kPipeMuxTcxo;
  uint32_t bcrUsb3 = 0, bcrDp = 0;
  uint32_t qsGeneral = kQsPipeUtmiClkSel | kQsPipe3PhystatusSw, extraInp = kQscratchSsDisable;
  uint32_t lockAfterUs = 4000;   // the ready poll passes
  std::map<uint64_t, uint32_t> qmp;
  Journal stores;
  std::vector<std::string> violations;
  std::map<uint64_t, unsigned> reads;            // every MMIO read, per address (the gated reads are visible here)
  std::function<bool(uint64_t)> dropOnRead;      // the clocks drop right after this read returns (the value is still delivered)
  uint64_t unreadable = 0;
  unsigned stores_ = 0;
  uint64_t timeUs = 0;
  bool started = false;          // the PCS start bits were written
  uint64_t startedAt = 0;

  uint32_t gccWord(uint32_t off) const
  {
    using pianohw::kGcc;
    if (off == kGccUsb3PhyGdsc) return phyGdsc ? kGdscPwrOn : kGdscSwCollapse;
    if (off == kGccUsb3PhyAux) return aux ? kCbcrClkEnable : kCbcrClkOff;
    if (off == kGccUsb3PhyComAux) return comAux ? kCbcrClkEnable : kCbcrClkOff;
    if (off == kGccUsb3PhyPipe) return pipe ? kCbcrClkEnable : kCbcrClkOff;
    if (off == kGccUsb3PhyPrimBcr) return bcrUsb3;
    if (off == kGccUsb3DpPhyPrimBcr) return bcrDp;
    if (off == kGccUsb3PhyPipeMux) return pipeMux;
    return kCbcrClkEnable;   // the core's five clocks when glue is on
  }
  uint32_t rd(uint64_t pa)
  {
    using pianohw::kGcc;
    ++reads[pa];
    uint32_t v = 0;
    if (pa == kTcsrUsb3ClkRef) v = ref ? 1u : 0u;
    else if (pa >= kGcc && pa < kGcc + 0x100000) v = glue ? gccWord(uint32_t(pa - kGcc)) : (kCbcrClkOff);
    else if (pa == kQscratch + kQsGeneralCfg) { CHECK(glue); v = qsGeneral; }
    else if (pa == kQscratch + kQscratchExtraInp) { CHECK(glue); v = extraInp; }
    else if (pa >= kQmp && pa < kQmp + kQmpBytes) {
      CHECK(glue && phyGdsc && aux && comAux && ref && !bcrUsb3 && !bcrDp);
      const uint64_t off = pa - kQmp;
      if (off == kPcs + kPcsStatus1) {
        const bool ready = started && timeUs - startedAt >= lockAfterUs;
        v = ready ? 0 : kPcsPhyStatus;
      } else {
        const auto it = qmp.find(pa);
        v = it == qmp.end() ? 0 : it->second;
      }
    }
    // The hook fires after the value is delivered: this read still sees the real bus, the next gate check sees the drop.
    if (dropOnRead && dropOnRead(pa)) {
      dropOnRead = nullptr;
      glue = false;
    }
    return pa == unreadable ? UINT32_MAX : v;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    using pianohw::kGcc;
    ++stores_;
    stores.push_back({pa, v});
    if (!glue) {
      violations.push_back("a store with the glue clocks off (K:7dffd78b342d)");
      return;
    }
    if (pa == kTcsrUsb3ClkRef) {
      ref = (v & 1u) != 0;
      return;
    }
    if (pa >= kGcc && pa < kGcc + 0x100000) {
      const uint32_t off = uint32_t(pa - kGcc);
      // The GDSC powers up when SW_COLLAPSE reads clear (PWR_ON is its status); a branch comes on with its enable bit.
      if (off == kGccUsb3PhyGdsc) phyGdsc = !(v & kGdscSwCollapse);
      else if (off == kGccUsb3PhyAux) aux = (v & kCbcrClkEnable) != 0;
      else if (off == kGccUsb3PhyComAux) comAux = (v & kCbcrClkEnable) != 0;
      else if (off == kGccUsb3PhyPipe) pipe = (v & kCbcrClkEnable) != 0;
      else if (off == kGccUsb3PhyPrimBcr) bcrUsb3 = v;
      else if (off == kGccUsb3DpPhyPrimBcr) bcrDp = v;
      else if (off == kGccUsb3PhyPipeMux) pipeMux = v & 3u;
      if (dropGlueAfterStores > 0 && --dropGlueAfterStores == 0) glue = false;
      if (dropPhyAfterStores > 0 && --dropPhyAfterStores == 0) comAux = false;
      return;
    }
    if (pa == kQscratch + kQsGeneralCfg) {
      qsGeneral = v;
      if (dropGlueAfterStores > 0 && --dropGlueAfterStores == 0) glue = false;
      if (dropPhyAfterStores > 0 && --dropPhyAfterStores == 0) comAux = false;
      return;
    }
    if (pa == kQscratch + kQscratchExtraInp) {
      extraInp = v;
      if (dropGlueAfterStores > 0 && --dropGlueAfterStores == 0) glue = false;
      if (dropPhyAfterStores > 0 && --dropPhyAfterStores == 0) comAux = false;
      return;
    }
    if (pa >= kQmp && pa < kQmp + kQmpBytes) {
      CHECK(phyGdsc && aux && comAux && ref && !bcrUsb3 && !bcrDp);
      qmp[pa] = v;
      if (dropGlueAfterStores > 0 && --dropGlueAfterStores == 0) glue = false;
      if (dropPhyAfterStores > 0 && --dropPhyAfterStores == 0) comAux = false;
      if (pa - kQmp == kPcs + kPcsStart) {
        started = (v & (kPcsSerdesStart | kPcsStartBit)) == (kPcsSerdesStart | kPcsStartBit);
        startedAt = timeUs;
      }
      return;
    }
    violations.push_back("a store outside the modelled blocks");
  }
  void delayUs(uint32_t us) { timeUs += us; }
  void sleepMs(uint32_t ms) { timeUs += uint64_t(ms) * 1000; }
  bool glueClocked() const { return glue; }
};

struct Hal {
  QmpModel &m;
  uint32_t rd(uint64_t pa) { return m.rd(pa); }
  void wr(uint64_t pa, uint32_t v) { m.wr(pa, v); }
  void delayUs(uint32_t us) { m.delayUs(us); }
  void sleepMs(uint32_t ms) { m.sleepMs(ms); }
  bool glueClocked() const { return m.glueClocked(); }
};

} // namespace pianousbhost::test
