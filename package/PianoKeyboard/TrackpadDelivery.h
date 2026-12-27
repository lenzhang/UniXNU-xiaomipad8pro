// SPDX-License-Identifier: GPL-2.0-only
// Origin: acidanthera/VoodooInput d897813718c2ef9ad143b6a86240fe52dcb1693e (GPL-2.0-only),
// VoodooInputSimulatorDevice.cpp, Copyright 2018 Alexandre Daoud and Kishor Prins.
// Trackpad::deliver and publish adapted to Piano's split pointer and MT devices.
// No feature tables imported. The wire IDs belong to Pointer, the delivered
// IDs to the native trackpad. A refused frame changes only the former.
#pragma once
#include "Wn8030Piano.h"

namespace pianokeyboard {
struct TrackpadDelivery {
  pianotouch::MtFinger delivered[kMtFrameFingers] = {};
  unsigned count = 0;
  bool resync = false;

  void result(const CoverMtFrame &frame, bool accepted)
  {
    resync = !accepted;
    if (resync) return;
    count = 0;
    for (unsigned i = 0; i < frame.n; ++i) {
      const auto &f = frame.f[i];
      if (f.state == pianotouch::kMtStateStart || f.state == pianotouch::kMtStateTouching)
        delivered[count++] = f;
    }
  }

  // Release the contacts HID actually took before starting a fresh set.
  void release(CoverMtOut *out)
  {
    if (count) CoverMt::end(delivered, count, out);
    else resync = false;
  }
};
}
