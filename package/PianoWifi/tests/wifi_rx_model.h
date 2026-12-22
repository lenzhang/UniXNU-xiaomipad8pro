// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../WifiHtt.h"

namespace wifi_test {

// Use model memory as the fake packet allocator. HTT only receives a CPU
// pointer and bus address, just as it does for a native page in the kext.
inline bool allocateRefill(pianowifi::HttRx &rx, pianowifi::Arena &memory,
                          uint32_t count = pianowifi::kRxRefillEntries - 1)
{
  using namespace pianowifi;
  rx.refillCache = memory.dpCache;
  for (uint32_t i = 0; i < count; ++i) {
    rx.refillVa[i] = arenaAllocDpPayload(memory, kRxBufferBytes, &rx.refillBus[i]);
    if (!rx.refillVa[i]) return false;
    if (rx.refillCache.line) rx.refillCache.invalidate(rx.refillVa[i], kRxBufferBytes, rx.refillCache.line);
  }
  return true;
}

}  // namespace wifi_test
