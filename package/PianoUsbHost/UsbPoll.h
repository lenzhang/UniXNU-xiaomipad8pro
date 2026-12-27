// SPDX-License-Identifier: BSD-2-Clause-Patent
// UsbPoll.h: the poll fallback of PianoUsbHostNub's interrupt source 0, when SPI 133 is unavailable or has stormed.
// Adapted from X1EUsbPoll.h of sqlsec/Snapdragon-Hackintosh PR #126 (Tinnci/Snapdragon-Hackintosh
// fb55148c2f0e4cbe99edad3d971c94dd4906cd7b, tools/stage1-kc/native-usb/X1EUsbPoll.h; BSD-2-Clause-Patent,
// Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors). Changes: rest() returns the sleep in milliseconds for the caller,
// so the replay's stand-in clock and the host test run the policy without a kernel stub; the 250 us receive bursts are the
// caller's business here (eligible = false).
//
// These DWC3 hosts deliver interrupts by polling. Active or recently busy controllers keep the 1 ms cadence; completely idle
// controllers back off cleanly (25 ms when no device is connected, 4 ms when a connected device has had zero IRQs for >= 250 ms)
// and snap back to 1 ms on the first connect-status change or xHCI interrupt.
#pragma once

namespace pianousbhost {
namespace usbpoll {
constexpr unsigned kActiveUs             = 250u;
constexpr unsigned kEmptyBackoffPolls    = 50u;
constexpr unsigned kEmptySleepMs         = 25u;
constexpr unsigned kConnIdleBackoffPolls = 250u;
constexpr unsigned kConnIdleSleepMs      = 4u;

struct Window {
    unsigned remaining = 0;
    unsigned idlePolls = 0;

    // One poll's sleep in ms. eligible/deliveredPendingIo are the 250 us receive-burst window (false, false in the nub).
    unsigned rest(bool eligible, bool deliveredPendingIo, bool anyIrqFired = true, bool hasConnectedPort = true)
    {
        if (anyIrqFired || deliveredPendingIo)
            idlePolls = 0;
        else if (idlePolls < kConnIdleBackoffPolls)
            ++idlePolls;

        if (eligible) {
            if (deliveredPendingIo)
                remaining = 4;
            else if (remaining > 0)
                --remaining;
        } else {
            remaining = 0;
        }
        if (!hasConnectedPort && idlePolls >= kEmptyBackoffPolls) return kEmptySleepMs;
        if (hasConnectedPort && idlePolls >= kConnIdleBackoffPolls) return kConnIdleSleepMs;
        return 1u;
    }
};
}  // namespace usbpoll
}  // namespace pianousbhost
