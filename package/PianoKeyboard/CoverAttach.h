// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from CoverAttach.h, yzddmr6/onepluspad-2pro-macos.
// Piano's WN8030 owns physical detection. Its a2 verdict can change with
// the connected bit still set. No UART sense pin or sampling loop here.
#pragma once
#include "Wn8030Piano.h"

namespace pianokeyboard {
struct TouchpadPolicy {
  bool userDisabled = false;

  void onDisconnect() { userDisabled = false; }

  // WN8030 state 21 carries enabled, the inverse of the pogo switch.
  // The f0 acknowledgment only gives command success.
  bool onState(uint8_t enabled)
  {
    const bool wasDisabled = userDisabled;
    if (enabled <= 1) userDisabled = !enabled;
    return userDisabled && !wasDisabled;
  }

  uint32_t command(uint32_t configured) const
  {
    // Preserve the existing "do not send" value. Restore an explicit
    // off at power-on even if the MCU forgot it while asleep.
    return configured == 2 || !userDisabled ? configured : 0;
  }
};

struct CoverAttach {
  TouchpadPolicy pad;
  bool failed = false;

  // A failed command must not loop on its own a1 refresh. Start again
  // on a fresh connection or when a probing/failed link becomes usable.
  bool begin(bool present, uint8_t state, bool changed)
  {
    if (!connectedBit(state)) {
      pad.onDisconnect();
      failed = false;
      return false;
    }
    if (keyboardLink(state) == KeyboardLink::failed) failed = true;
    return !present || (failed && changed && keyboardLink(state) == KeyboardLink::ok);
  }

  void complete(uint8_t state, bool sent)
  {
    failed = !sent || keyboardLink(state) == KeyboardLink::failed;
  }
};
}
