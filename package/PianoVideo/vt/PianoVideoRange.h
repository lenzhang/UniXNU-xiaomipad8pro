// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianovideo {
// CoreVideo uses the same plane geometry for either range at a given depth.
constexpr uint32_t decodePixelFormat(uint32_t depth, bool fullRange) {
  if (depth == 10) return fullRange ? 0x78663230u : 0x78343230u; // xf20, x420
  return fullRange ? 0x34323066u : 0x34323076u;                // 420f, 420v
}
}
