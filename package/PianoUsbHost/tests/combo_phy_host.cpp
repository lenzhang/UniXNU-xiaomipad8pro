// SPDX-License-Identifier: GPL-2.0-only
// gpl-2.0-only/ComboPhy.h: the display and USB 3 on one PHY, each joining and leaving a running other half without a reset of it, on the
// board's register model.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 -I../../include combo_phy_host.cpp -o /tmp/combo_phy_host && /tmp/combo_phy_host
#include "BoardModel.h"
#include <cstring>
#include "gpl-2.0-only/ComboPhy.h"
using namespace boardmodel;

int main()
{
  for (const bool reverse : {false, true})
    for (const bool displayFirst : {false, true}) {
      Board b;
      Hal hal{b};
      ComboPhy<Hal> phy(hal);
      const PhyHalf first = displayFirst ? kPhyDisplay : kPhyUsb3, second = displayFirst ? kPhyUsb3 : kPhyDisplay;
      CHECK(phy.on(first, false, reverse));
      const unsigned resets = b.phyResets;
      CHECK(b.phyMode() == (kPhyModeDp | kPhyModeUsb3) && b.phyReverse() == reverse);
      CHECK(phy.on(second, false, reverse) && b.usb3Up());
      CHECK(b.phyResets == resets);                                       // the first half's link stands
      CHECK(!phy.fits(true, reverse) && !phy.fits(false, !reverse));
      CHECK(!phy.on(kPhyDisplay, true, reverse) && !strcmp(phy.failure, "the other half has other pins") && b.phyResets == resets);
      phy.off(first);
      CHECK(b.phyResets == resets && b.usb3Up() == displayFirst);         // the second one's too
      phy.off(first);
      phy.off(second);
      CHECK(!b.usb3Up() && phy.fits(true, !reverse));
      CHECK(phy.on(kPhyDisplay, true, !reverse) && b.phyMode() == kPhyModeDp && b.phyReverse() == !reverse);
      CHECK(!phy.on(kPhyUsb3, true, !reverse) && !strcmp(phy.failure, "the display has all lanes"));
    }

  // USB 3's words are where the PHY has them: a word of each table, and each lane's own.
  {
    Board b;
    Hal hal{b};
    ComboPhy<Hal> phy(hal);
    CHECK(phy.on(kPhyUsb3, false, false));
    CHECK(b.qmp[0x1000 + 0x110] == 0x1a && b.qmp[0x1400 + 0xe4] == 0x21 && b.qmp[0x1800 + 0xe4] == 0x05);
    CHECK(b.qmp[0x1600 + 0x118] == 0x0c && b.qmp[0x1a00 + 0x118] == 0x0c && b.qmp[0x1e00 + 0x1dc] == 0x4b && b.qmp[0x2100 + 0x18] == 0xf8);
  }
  // A PLL that does not lock, and missing supplies: the half is off again, and the PHY is free for the next one.
  {
    Board b;
    Hal hal{b};
    ComboPhy<Hal> phy(hal);
    b.phyFails = true;
    CHECK(!phy.on(kPhyUsb3, false, false) && !strcmp(phy.failure, "USB 3 PHY start") && phy.fits(true, true));
    b.phyFails = false;
    CHECK(phy.on(kPhyDisplay, false, true));
    b.phyFails = true;
    const unsigned resets = b.phyResets;
    CHECK(!phy.on(kPhyUsb3, false, true) && b.phyResets == resets);       // the display goes on
    phy.off(kPhyDisplay);
    hal.railsOk = false;
    const unsigned stores = b.phyStores;
    CHECK(!phy.on(kPhyDisplay, true, false) && !strcmp(phy.failure, "PHY rails") && b.phyStores == stores);
  }
  // The system's sleep stopped the clocks first: nothing is written to the PHY.
  {
    Board b;
    Hal hal{b};
    ComboPhy<Hal> phy(hal);
    CHECK(phy.on(kPhyDisplay, true, false));
    b.aux = false;
    phy.off(kPhyDisplay);
    CHECK(phy.fits(false, true));
  }
  std::puts("combo-phy: ok");
}
