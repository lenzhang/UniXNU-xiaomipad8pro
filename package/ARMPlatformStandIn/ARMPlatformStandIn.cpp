// SPDX-License-Identifier: GPL-2.0-or-later
// Stand-in for AppleARMPlatform and AppleIISController (scripts/kc-build.py "stands_in_for"): IOMobileGraphicsFamily and the kexts it
// needs (IOAVFamily; AppleM2ScalerCSCDriver has its own stand-in, ScalerStandIn.cpp) link against them, but they are Apple SoC drivers this platform does not
// have (ArmDTPlatform publishes the devices), and the source-built kernel's larger __TEXT covers AppleARMPlatform's in the
// collection. The kept kexts only look up optional platform functions and type-check providers, so the stand-in gives them
// what an absent function or a provider of another class gives: no function, and classes no object of theirs belongs to. One object of
// ours is an AppleARMIODevice: the published GPU (package/PianoA830, W-648), which programs look for as one.
#include "AppleARMIODevice.h"
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include "SymbolBindings.h"

OSDefineMetaClassAndStructors(AppleARMIODevice, IOService)

class AppleARMIISDevice : public IOService {
    OSDeclareDefaultStructors(AppleARMIISDevice)
};
OSDefineMetaClassAndStructors(AppleARMIISDevice, IOService)

class AppleARMFunction : public OSObject {
public:
    static AppleARMFunction *withProvider(IORegistryEntry *, const char *);
    static AppleARMFunction *withProvider(IORegistryEntry *, const OSSymbol *);
    static void registerFunctionParent(IOService *, IOService *);
};

AppleARMFunction *AppleARMFunction::withProvider(IORegistryEntry *, const char *) {return nullptr;}
AppleARMFunction *AppleARMFunction::withProvider(IORegistryEntry *, const OSSymbol *) {return nullptr;}
void AppleARMFunction::registerFunctionParent(IOService *, IOService *) {}

// The platform function names the kept kexts pass to callPlatformFunction: nothing implements them here.
extern "C" {
const OSSymbol *gAppleARMFunctionCall;
const OSSymbol *gAppleARMPEFindCoproviderKey;
}

namespace {
const armplatformstandin::SymbolBinding<OSSymbol> kPlatformSymbols[] = {
    {gAppleARMFunctionCall, "AppleARMFunctionCall"},
    {gAppleARMPEFindCoproviderKey, "AppleARMPEFindCoprovider"},
};
}

extern "C" kern_return_t native_kext_start(kmod_info_t *, void *)
{
    return armplatformstandin::bindSymbols(kPlatformSymbols) ? KERN_SUCCESS : KERN_RESOURCE_SHORTAGE;
}

extern "C" kern_return_t native_kext_stop(kmod_info_t *, void *)
{
    armplatformstandin::unbindSymbols(kPlatformSymbols);
    return KERN_SUCCESS;
}
