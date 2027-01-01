// SPDX-License-Identifier: GPL-2.0-or-later
// UniXNU-piano: a stand-in for the boot firmware's NVRAM identity (docs/identity.md section 11), compiled into ARMPlatformStandIn
// (tooling/k27/build-native-standin.sh) and matched on IOResources (tooling/k27/kext/ARMPlatformStandIn.json). No hardware access.
//
// On a Mac the boot firmware hands macOS the board serial and the ROM as NVRAM variables, and Apple's identity services read them
// beside the device tree. Here the device tree carries both since the identity file (docs/identity.md section 10) and NVRAM cannot
// keep them across boots (package/include/PianoUnitIdentity.h says why), so this service copies them in once per boot, before any
// daemon asks. It publishes verdicts only: the two registry properties below and one console line, never a value.
//
// The same moment serves the user's "yes" to macOS's Dynamic Island (docs/island.md, package/include/PianoIsland.h): two values of
// the device tree, before the first program asks libMobileGestalt for them.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include "PianoIsland.h"
#include "PianoUnitIdentity.h"

class PianoNvramIdentityStandIn : public IOService {
    OSDeclareDefaultStructors(PianoNvramIdentityStandIn)

public:
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(PianoNvramIdentityStandIn, IOService)

bool PianoNvramIdentityStandIn::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    const char *const island = pianoisland::verdictWord(pianoisland::applyFromBootLine());
    setProperty("PianoIsland", island);
    IOLog("ARMPlatformStandIn: Dynamic Island %s\n", island);
    // The device tree and IODTNVRAM are static by now: the platform expert published both before any matching began.
    const pianounitidentity::Report report = pianounitidentity::publishFromDeviceTree();
    setProperty("PianoNvramIdentityMLB", pianounitidentity::verdictWord(report.mlb));
    setProperty("PianoNvramIdentityROM", pianounitidentity::verdictWord(report.rom));
    char text[pianounitidentity::kTextBytes];
    pianounitidentity::describe(report, text, sizeof text);
    IOLog("ARMPlatformStandIn: PianoNvramIdentityV1 %s\n", text);
    registerService();
    return true;
}
