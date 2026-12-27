// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/soc/display/Sm8750Dpu/DpuHw.h. See LICENSE.full-still-1227.
#pragma once
#include "DpuModes.h"

namespace pianodpu {
namespace idle {
constexpr unsigned kStillHz = 30;   // the bottom of Piano's stock DFPS group
constexpr uint32_t kStillClocks = modes::kPixelClockHz / kStillHz;
}
constexpr uint32_t kIntfAvrMode = 0x274, kIntfAvrVtotal = 0x27c;
constexpr uint32_t kDsiVidAvr = 1u << 29;   // VID_CFG0, Qualcomm dsi_ctrl_hw_cmn_setup_avr(): wait for a late frame
}
