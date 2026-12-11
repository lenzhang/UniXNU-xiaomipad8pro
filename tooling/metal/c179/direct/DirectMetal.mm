/* SPDX-License-Identifier: MIT */
#include "DirectMetal.inc"
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <objc/message.h>
#include <pthread.h>
#include <unistd.h>

namespace {
#include "DirectSourceCompiler.inc"
} // namespace
#include "DirectCommands.inc"
#include "DirectRender.inc"
#include "DirectBlit.inc"
#include "DirectDevice.inc"
#include "DirectScanout.inc"

extern "C" id native_bridge_metal_open_direct(io_service_t service, uint64_t registryID)
{
    static NAMDirectDevice* opened;
    @synchronized([NAMDirectDevice class]) {
        if (opened)
            return opened;
        if (!service || !native_adreno_direct_master_enabled())
            return nil;
        try {
            auto* device = [NAMDirectDevice new];
            device->backend = std::make_unique<render::MetalBackend>(service);
            device->worker = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.direct", DISPATCH_QUEUE_SERIAL);
            device->callbacks = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.callbacks", DISPATCH_QUEUE_SERIAL);
            device->presentation = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.presentation", DISPATCH_QUEUE_SERIAL);
            device.registryID = registryID;
            if (Protocol* spi = objc_getProtocol("MTLDeviceSPI"))
                class_addProtocol(NAMDirectDevice.class, spi);
            opened = device;
            startScanout(device);
            return opened;
        } catch (const std::exception& error) {
            fprintf(stderr, "native-metal direct: cannot open the accelerator: %s\n", error.what());
            return nil;
        }
    }
}
