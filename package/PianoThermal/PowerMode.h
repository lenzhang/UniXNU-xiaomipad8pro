// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// From drivers/soc/thermal/Governor.h. See NOTICE-full-pressure-1227.md.
#pragma once
#include <stdint.h>
namespace pianothermal::mode {
constexpr uint32_t kLowPowerCapKhz = 2400000;

// The ceiling in force: the user's cap*_khz (0 none) and Low Power Mode's, whichever is lower.
constexpr uint32_t effectiveCapKhz(uint32_t userCapKhz, bool lowPower)
{
  return lowPower && (!userCapKhz || userCapKhz > kLowPowerCapKhz) ? kLowPowerCapKhz : userCapKhz;
}
} // namespace pianothermal::mode
