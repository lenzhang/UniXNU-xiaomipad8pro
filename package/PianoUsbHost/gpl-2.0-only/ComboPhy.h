// SPDX-License-Identifier: GPL-2.0-only
// The USB-C port's QMP combo PHY: what the display and USB 3 share, and the USB 3 half; the display driver runs the other half
// (package/PianoDp). Registers, order and bounds are Linux's (drivers/phy/qualcomm/phy-qcom-qmp-combo.c with
// sm8750_usb3dpphy_cfg, in yzddmr6/linux-sm8750@erhai-v1.0.2). Portable: the Hal is XhciHost.h's plus rails().
// Copyright (c) 2017, The Linux Foundation. All rights reserved.
//
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, 387a5fbac7e0f191c4e71a40f6877f4610c178c8, as it stands at
// 8ba1bacd308cd8c9f370867ffa0f331450a854c4, drivers/soc/usb/host/Sm8750UsbHost/ComboPhy.h; GPL-2.0-only (LICENSE here).
// Piano's own: the word lists and register names of UsbHostHw.h, the supplies read instead of voted (rails(): NativeUfs, the DSI PHY and
// the M31 PHY hold them), and the PHY's reads taken as the one byte the register has (the bus repeats it in all four lanes).
#pragma once
#include "../XhciHost.h"

namespace pianousbhost {

enum PhyHalf : uint8_t { kPhyDisplay = 1, kPhyUsb3 = 2 };

constexpr uint32_t kGdscHwControl = 1u << 1, kGdscSwOverride = 1u << 2;
constexpr uint32_t kDpPhyPdPsr = 1u << 1;   // DP_PHY_PD_CTL: the display's half powered down
constexpr uint32_t kResetsDp = kSwDpPhyReset | kSwDpPhyResetMux, kResetsUsb3 = kSwUsb3PhyReset | kSwUsb3PhyResetMux,
                   kResets = 0x3f;   // USB4's as well
constexpr uint32_t kPhyResets[] = {kGccUsb3PhyPrimBcr, kGccUsb3DpPhyPrimBcr},
                   kPhyClocks[] = {pianohw::kGccUsb3PhyAux, pianohw::kGccUsb3PhyComAux};

template <class Hal>
class ComboPhy {
 public:
  explicit ComboPhy(Hal &hal) : h_(hal) {}
  ComboPhy(const ComboPhy &) = delete;
  ComboPhy &operator=(const ComboPhy &) = delete;

  const char *failure = nullptr;   // of the last on()

  // Whether a half may come on with these pins: the other one cannot be on with others. four: all lanes are the display's.
  bool fits(bool four, bool reverse) const { return !users_ || (four == four_ && reverse == reverse_); }
  // Linux has a mode of USB 3 alone. It is not used: a display that joins a USB 3 session would need the reset of both halves.
  bool on(PhyHalf half, bool four, bool reverse)
  {
    failure = nullptr;
    if (!fits(four, reverse)) return fail("the other half has other pins");
    if (!users_ && !common(four, reverse)) return false;
    users_ |= half;
    if (half != kPhyUsb3 || usb3On()) return true;
    off(half);
    return false;
  }
  // Clocks, power domain and rails stay: USB's high-speed side shares them.
  void off(PhyHalf half)
  {
    if (!(users_ & half)) return;
    users_ &= uint8_t(~half);
    // The system's sleep may have stopped the PHY's clocks first, and a write to it hangs then.
    for (const uint32_t branch : kPhyClocks)
      if (!branchOn(h_.rd(pianohw::kGcc + branch))) return;
    if (half == kPhyDisplay) return h_.wr(kQmp + kDpPhy + kDpPhyPdCtl, kDpPhyPdPsr);
    set(kPcs + kPcsSwReset, 0, 1);
    set(kPcs + kPcsStart, kPcsSerdesStart | kPcsStartBit, 0);
    set(kPcs + kPcsPowerDown, kSwPwrdn, 0);
  }

 private:
  Hal &h_;
  uint8_t users_ = 0;
  bool four_ = false, reverse_ = false;   // while it has users

  bool fail(const char *step)
  {
    failure = step;
    return false;
  }
  void set(uint32_t offset, uint32_t clear, uint32_t bits) { h_.wr(kQmp + offset, (h_.rd(kQmp + offset) & 0xff & ~clear) | bits); }
  // lane: 1 or 2 for a lane's bank, whose own words the table marks; 0 for a block both lanes share.
  template <unsigned N> void write(uint32_t at, const QmpReg (&table)[N], uint8_t lane = 0)
  {
    for (const QmpReg &w : table)
      if (!w.lane || w.lane == lane) h_.wr(kQmp + at + w.offset, w.value);
  }
  bool clockOn(uint32_t branch)
  {
    const uint64_t pa = pianohw::kGcc + branch;
    h_.wr(pa, h_.rd(pa) | pianohw::kCbcrClkEnable);
    return waitBits(h_, pa, pianohw::kCbcrClkOff, 0, 1000, 10, nullptr);
  }

  // qmp_combo_com_init
  bool common(bool four, bool reverse)
  {
    using namespace pianohw;
    if (!h_.rails()) return fail("PHY rails");
    h_.wr(kTcsrUsb3ClkRef, h_.rd(kTcsrUsb3ClkRef) | 1);
    const uint64_t gdsc = kGcc + kGccUsb3PhyGdsc;
    h_.wr(gdsc, (h_.rd(gdsc) & ~(kGdscHwControl | kGdscSwOverride | kGdscSwCollapse)) | kGdscRetainFf);
    if (!waitBits(h_, gdsc + kGdscCfgOff, kGdscPowerUpComplete, kGdscPowerUpComplete, 1500, 1, nullptr)) return fail("PHY power domain");
    for (unsigned asserted = 2; asserted--;)
      for (const uint32_t bcr : kPhyResets) {
        h_.wr(kGcc + bcr, (h_.rd(kGcc + bcr) & ~1u) | asserted);
        (void)h_.rd(kGcc + bcr);
        h_.delayUs(1);
      }
    for (const uint32_t branch : kPhyClocks)
      if (!clockOn(branch)) return fail("PHY clocks");
    h_.wr(kGcc + pianousbhost::kGccUsb3PhyPipeMux, (h_.rd(kGcc + pianousbhost::kGccUsb3PhyPipeMux) & ~3u) | kPipeMuxPhy);
    h_.wr(kGcc + kGccUsb3PhyPipe, h_.rd(kGcc + kGccUsb3PhyPipe) | kCbcrClkEnable);

    set(kDpComPowerDown, 0, kSwPwrdn);
    set(kDpComResetOvrd, 0, kResets);
    h_.wr(kQmp + kDpComTypec, kTypecPortSelectMux | (reverse ? kTypecPortSelectVal : 0));
    h_.wr(kQmp + kDpComPhyMode, four ? kPhyModeDp : kPhyModeDp | kPhyModeUsb3);
    set(kDpComResetOvrd, four ? kResetsDp : kResetsDp | kResetsUsb3, 0);
    set(kDpComSwi, 3, 0);
    set(kDpComSwReset, 1, 0);
    set(kPcs + kPcsPowerDown, 0, kSwPwrdn);
    four_ = four;
    reverse_ = reverse;
    return true;
  }

  // qmp_combo_usb_power_on. Both lane pairs get the tables; the port select says which one USB 3 is on.
  bool usb3On()
  {
    if (four_) return fail("the display has all lanes");
    set(kPcs + kPcsPowerDown, 0, kSwPwrdn);
    write(kUsb3Serdes, kQmpUsb3Serdes);
    write(kUsb3Txa, kQmpUsb3Tx, 1);
    write(kUsb3Txb, kQmpUsb3Tx, 2);
    write(kUsb3Rxa, kQmpUsb3Rx, 1);
    write(kUsb3Rxb, kQmpUsb3Rx, 2);
    write(kPcs, kQmpUsb3Pcs);
    write(kUsb3PcsUsb, kQmpUsb3PcsUsb);
    set(kPcs + kPcsSwReset, 1, 0);
    set(kPcs + kPcsStart, 0, kPcsSerdesStart | kPcsStartBit);
    return waitBits(h_, kQmp + kPcs + kPcsStatus1, kPcsPhyStatus, 0, 10000, 200, nullptr) || fail("USB 3 PHY start");
  }
};

}  // namespace pianousbhost
