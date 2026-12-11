/* SPDX-License-Identifier: MIT */
#include "DirectMetal.inc"
#include "DirectCommands.inc"
#include "DirectRender.inc"
#include "DirectBlit.inc"
#include "DirectDevice.inc"
#include "DirectScanout.inc"

extern "C" id native_bridge_metal_open_direct(io_service_t service, uint64_t registryID)
{
    if (!native_adreno_direct_master_enabled())
        return nil;
    return makeMetal<id>(nullptr, MTLCommandBufferErrorDomain, [&] {
        auto* device = [NAMDirectDevice new];
        device->backend = std::make_unique<render::MetalBackend>(service);
        device->worker = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.direct", DISPATCH_QUEUE_SERIAL);
        device->callbacks = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.callbacks", DISPATCH_QUEUE_SERIAL);
        device->presentation = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.presentation", DISPATCH_QUEUE_SERIAL);
        device.registryID = registryID;
        startScanout(device);
        return device;
    });
}
