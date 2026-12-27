// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// Sm8750DpuSteady.h and DpuFlip.h. Keep the panel at its rate for a still
// picture too. The panel may be asleep. Only the timing worker changes it.
#pragma once

namespace pianodpu {
class PenDemand {
  unsigned clients = 0;

 public:
  bool steady() const { return clients != 0; }

  // Under the slices lock, including the per-connection bit. An outgoing
  // login session can close after its successor has already taken a hold.
  bool change(bool &held, bool on)
  {
    if (on == held) return false;
    const bool before = steady();
    held = on;
    if (on) ++clients;
    else --clients;
    return before != steady();
  }
};
}  // namespace pianodpu
