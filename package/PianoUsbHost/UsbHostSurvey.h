// SPDX-License-Identifier: GPL-2.0-or-later
// The USB blocks' pins, clocks and combo PHY as other drivers read them (package/PianoDp's survey), and when they may: portable, no
// store anywhere in this file. Every MMIO access goes through Load, a function of a physical address that returns the 32-bit word
// there. The TLMM, GCC and TCSR words are always on; the PHY's are loaded only while its power domain and its aux and com_aux clocks
// read on in the same pass (a load from an unclocked block can stall the bus or reset the SoC).
#pragma once
#include <stdint.h>
#include "UsbHostHw.h"

namespace pianousbhost {

// ------------------------------------------------------------------------------------------------------------- TLMM pins
struct PinDecode {
  unsigned pull, function, driveMa;
  bool outputEnable, in, out;
};
inline PinDecode decodePin(uint32_t cfg, uint32_t io)
{
  PinDecode d;
  d.pull = cfg & 3u;
  d.function = (cfg >> 2) & 0xfu;
  d.driveMa = (((cfg >> 6) & 7u) + 1) * 2;
  d.outputEnable = (cfg >> 9) & 1u;
  d.in = io & 1u;
  d.out = (io >> 1) & 1u;
  return d;
}
inline const char *pullName(unsigned pull) { return pull == 0 ? "none" : pull == 1 ? "down" : pull == 2 ? "keeper" : "up"; }

struct PinWords {
  uint32_t cfg = 0, io = 0;
};
struct Pins {
  PinWords orientation, sda, scl;
};
template <class Load> Pins surveyPins(Load &&load)
{
  Pins p;
  p.orientation = {load(tlmmCfg(kGpioOrientation)), load(tlmmIo(kGpioOrientation))};
  p.sda = {load(tlmmCfg(kGpioMuxSda)), load(tlmmIo(kGpioMuxSda))};
  p.scl = {load(tlmmCfg(kGpioMuxScl)), load(tlmmIo(kGpioMuxScl))};
  return p;
}

// ---------------------------------------------------------------------------------------------------------- clocks (GCC)
struct Clocks {
  uint32_t usb30Gdsc = 0, master = 0, sleep = 0, mockUtmi = 0, cfgNoc = 0, aggre = 0;
  uint32_t phyGdsc = 0, aux = 0, comAux = 0, pipe = 0, pipeMux = 0, clkrefUsb2 = 0, clkrefUsb3 = 0;
  bool coreOn = false, phyOn = false;
};
inline bool gdscOn(uint32_t v)
{
  return (v & (pianohw::kGdscPwrOn | pianohw::kGdscSwCollapse)) == pianohw::kGdscPwrOn;
}
inline bool branchOn(uint32_t v) { return (v & pianohw::kCbcrClkOff) == 0; }
template <class Load> Clocks surveyClocks(Load &&load)
{
  using namespace pianohw;
  Clocks c;
  c.usb30Gdsc = load(kGcc + kGccUsb30Gdsc);
  c.master = load(kGcc + kGccUsb30Master);
  c.sleep = load(kGcc + kGccUsb30Sleep);
  c.mockUtmi = load(kGcc + kGccUsb30MockUtmi);
  c.cfgNoc = load(kGcc + kGccCfgNocUsb3Axi);
  c.aggre = load(kGcc + kGccAggreUsb3Axi);
  c.phyGdsc = load(kGcc + kGccUsb3PhyGdsc);
  c.aux = load(kGcc + kGccUsb3PhyAux);
  c.comAux = load(kGcc + kGccUsb3PhyComAux);
  c.pipe = load(kGcc + kGccUsb3PhyPipe);
  c.pipeMux = load(kGcc + kGccUsb3PhyPipeMux);
  c.clkrefUsb2 = load(kTcsrUsb2ClkRef);
  c.clkrefUsb3 = load(kTcsrUsb3ClkRef);
  // PianoDwc3's rule for its own probe (clocksOn()): the power domain and the three clocks of the register interface.
  c.coreOn = gdscOn(c.usb30Gdsc) && branchOn(c.master) && branchOn(c.cfgNoc) && branchOn(c.aggre);
  c.phyOn = gdscOn(c.phyGdsc) && branchOn(c.aux) && branchOn(c.comAux);
  return c;
}
// ------------------------------------------------------------------------------------------------------------- QMP PHY
struct Qmp {
  bool read = false;
  uint32_t phyMode = 0, swReset = 0, powerDown = 0, swi = 0, typec = 0, typecPwrdn = 0, resetOvrd = 0;
  uint32_t pcsSwReset = 0, pcsStatus1 = 0, pcsPowerDown = 0, pcsStart = 0, dpPdCtl = 0, dpMode = 0;
};
template <class Load> Qmp surveyQmp(const Clocks &c, bool enabled, Load &&load)
{
  Qmp q;
  if (!enabled || !c.phyOn) return q;
  q.read = true;
  q.phyMode = load(kQmp + kDpComPhyMode);
  q.swReset = load(kQmp + kDpComSwReset);
  q.powerDown = load(kQmp + kDpComPowerDown);
  q.swi = load(kQmp + kDpComSwi);
  q.typec = load(kQmp + kDpComTypec);
  q.typecPwrdn = load(kQmp + kDpComTypecPwrdn);
  q.resetOvrd = load(kQmp + kDpComResetOvrd);
  q.pcsSwReset = load(kQmp + kPcs + kPcsSwReset);
  q.pcsStatus1 = load(kQmp + kPcs + kPcsStatus1);
  q.pcsPowerDown = load(kQmp + kPcs + kPcsPowerDown);
  q.pcsStart = load(kQmp + kPcs + kPcsStart);
  q.dpPdCtl = load(kQmp + kDpPhy + kDpPhyPdCtl);
  q.dpMode = load(kQmp + kDpPhy + kDpPhyMode);
  return q;
}
inline const char *qmpModeName(uint32_t phyMode)
{
  switch (phyMode & 3u) {
    case 1: return "USB3 only";
    case 2: return "DP only (4 lanes)";
    case 3: return "USB3 + DP (2 lanes)";
    default: return "neither";
  }
}
// The lane orientation the PHY was set to: 0 not software-selected (the PHY's own CC input), 1 normal, 2 reverse.
inline unsigned qmpOrientation(uint32_t typec)
{
  if (!(typec & kTypecPortSelectMux)) return 0;
  return (typec & kTypecPortSelectVal) ? 2 : 1;
}

}  // namespace pianousbhost
