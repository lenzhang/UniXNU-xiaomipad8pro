// SPDX-License-Identifier: GPL-2.0-or-later
// UniXNU-piano: a stand-in for the class whose "vendor-id" names the maker of the Wi-Fi module (docs/identity.md section 9), compiled
// into ARMPlatformStandIn and matched on IOResources. No hardware access.
//
// Apple's BlueTool asks MobileGestalt for that maker each time bluetoothd starts or stops the controller, and MobileGestalt waits 5 s
// for an AppleOLYHAL to be matched. The string is in the personality (tooling/k27/kext/ARMPlatformStandIn.json). BlueTool tells the
// makers of Apple's Broadcom modules apart by it and takes any other name for none of them.
#include <IOKit/IOService.h>

class AppleOLYHAL : public IOService {
    OSDeclareDefaultStructors(AppleOLYHAL)

public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) return false;
        registerService();   // already matched when it is asked for: no wait
        return true;
    }
};
OSDefineMetaClassAndStructors(AppleOLYHAL, IOService)
