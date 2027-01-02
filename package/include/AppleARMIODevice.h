// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOService.h>

// The class of an Apple chip's devices. The stand-in for AppleARMPlatform defines it (package/ARMPlatformStandIn); a kext that derives
// from it names com.unixnu.driver.ARMPlatformStandIn among its libraries.
class AppleARMIODevice : public IOService {
    OSDeclareDefaultStructors(AppleARMIODevice)
};
