/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
/* Host-test fixture: the port notifications (PAN, owner 0x800c, opcode 0x16) and the xHCI register values a real USB-C dock
 * produced on the tablet on 2026-12-13 (a VIA Labs dock, vid 0x2109, with a DisplayPort monitor and a USB mouse; DP alt mode,
 * pin assignment D = 2 DP lanes beside USB 3, mux 3). Bytes exactly as the firmware sent them; nothing here is synthesized.
 * The pmic_glink header type of every PAN is 2 (PMIC_GLINK_NOTIFY), not 1. Header-only, no dependencies: tests only. */
#pragma once
#include <stdint.h>

namespace pianodock20261213 {

// attach: alt mode entered, pin D, HPD low (payload[8] = 0x04)
constexpr uint8_t kPanAttach[32] = {0x0c, 0x80, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x16, 0x00, 0x01, 0xff, 0x00, 0x00, 0x03, 0x94,
                                    0x09, 0x21, 0x01, 0xff, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
// 1.8 s later: the monitor's HPD high (payload[8] = 0x44)
constexpr uint8_t kPanHpdHigh[32] = {0x0c, 0x80, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x16, 0x00, 0x01, 0xff, 0x00, 0x00, 0x03, 0xff,
                                     0x09, 0x21, 0x01, 0xff, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
// detach: SVID DisplayPort, mux 0 (no connection), orientation 2 (none)
constexpr uint8_t kPanDetach[32] = {0x0c, 0x80, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x16, 0x00, 0x01, 0xff, 0x00, 0x02, 0x00, 0xff,
                                    0x00, 0x00, 0x01, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

// The host session of the same plug (xHCI 1.20, 2 root ports: port 1 USB 2, port 2 USB 3).
constexpr uint32_t kPortscHsBeforeReset = 0x000206e1;   // CCS, PP, PLS 7 (polling), full-speed pre-reset, CSC
constexpr uint32_t kPortscHsSuspended = 0x0e000e63;     // +1.0 s: CCS|PED, PLS 3 (U3), PP, high speed, WCE|WDE|WOE
constexpr uint32_t kPortscSsSuspended = 0x0e001263;     // +1.0 s: CCS|PED, PLS 3 (U3), PP, SuperSpeed, WCE|WDE|WOE
constexpr uint32_t kPortscSsAfterFailure = 0x0e001203;  // +17 s: the SS port once its device object was destroyed: CCS|PED, PLS 0 (U0)
constexpr uint32_t kUsbCmdRunning = 0x0000040d, kUsbStsRunning = 0x00000018, kUsbStsHostError = 0x00001019;
constexpr uint32_t kAddressDeviceTrb = 0x01002c01;      // slot 1, BSR 0
constexpr uint32_t kStopEndpointTrb = 0x02013c01;       // slot 2, endpoint 1 (EP0): no event for 2001 ms on the suspended port

}  // namespace pianodock20261213
