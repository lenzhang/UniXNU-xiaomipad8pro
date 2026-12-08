// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cassert>
#include <cstdint>
#include <cstdio>

using IOReturn = int32_t;
struct IOMobileFramebufferUserClient;

static constexpr IOReturn kIOReturnSuccess = 0;
static constexpr IOReturn kIOReturnBusy = -1;
static constexpr IOReturn kIOReturnOffline = -2;

#define GOPLOG(...) ((void)0)

struct IOMobileFramebufferLegacy {
    IOReturn familyResult = kIOReturnBusy;
    virtual IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int)
    {
        return familyResult;
    }
};

struct NativeGopDisplay : IOMobileFramebufferLegacy {
    uint32_t lastCompleted = 0;
    bool fDirectMayFetch = false;
    bool online = true;
    uint64_t fWaitFailures = 0;
    uint64_t fWaitReleased = 0;

    bool presentationOnline() const { return online; }
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
};

static constexpr auto kLastCompletedSwap = &NativeGopDisplay::lastCompleted;

template <typename T>
T &at(NativeGopDisplay *display, T NativeGopDisplay::*field)
{
    return display->*field;
}
