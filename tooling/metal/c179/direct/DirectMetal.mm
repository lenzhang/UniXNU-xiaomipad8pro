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
#include "DirectStitch.inc"
#include "DirectReflection.inc"
#include "DirectRayTracing.inc"
#include "DirectCommands.inc"
#include "DirectRayEncoder.inc"
#include "DirectRender.inc"
#include "DirectBlit.inc"
#include "DirectDevice.inc"
#include "DirectScanout.inc"

static Class directDeviceClass()
{
    Class base = objc_getClass("_MTLDevice");
    const char* forceNSObject = getenv("NMB_DEVICE_BASE_NSOBJECT");
    if (!base || (forceNSObject && strcmp(forceNSObject, "1") == 0))
        base = NSObject.class;

    // The donor methods use only our C++ singleton. Metal owns all inherited ivars.
    Class cls = objc_allocateClassPair(base, "NAMDirectDevice", 0);
    if (!cls)
        return Nil;
    unsigned count = 0;
    Method* methods = class_copyMethodList(NAMDirectDeviceMethods.class, &count);
    for (unsigned i = 0; i < count; ++i)
        class_addMethod(cls, method_getName(methods[i]), method_getImplementation(methods[i]),
                        method_getTypeEncoding(methods[i]));
    free(methods);
    class_addProtocol(cls, @protocol(MTLDevice));
    if (Protocol* spi = objc_getProtocol("MTLDeviceSPI"))
        class_addProtocol(cls, spi);
    objc_registerClassPair(cls);
    return cls;
}

extern "C" id native_bridge_metal_open_direct(io_service_t service, uint64_t registryID)
{
    @synchronized(NAMDirectDeviceMethods.class) {
        if (gDirectDeviceState)
            return gDirectDeviceState->device;
        if (!service)
            return nil;
        if (!native_adreno_direct_master_enabled()) {
            piano::direct::record_failure(piano::direct::FailureReason::device_open_failed,
                                          "op=open_direct cause=master_disabled");
            return nil;
        }
        static const Class cls = directDeviceClass();
        if (!cls) {
            piano::direct::record_failure(piano::direct::FailureReason::device_open_failed,
                                          "op=open_direct cause=class_alloc_failed");
            return nil;
        }
        try {
            auto state = std::make_unique<DirectDeviceState>();
            state->backend = std::make_unique<render::MetalBackend>(service);
            state->worker = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.direct", DISPATCH_QUEUE_SERIAL);
            state->callbacks = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.callbacks", DISPATCH_QUEUE_SERIAL);
            dispatch_queue_set_specific(state->callbacks, &state->callbacks, state.get(), nullptr);
            state->presentation = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.presentation", DISPATCH_QUEUE_SERIAL);
            state->port = service;
            state->registryID = registryID;
            state->device = [[cls alloc] initWithAcceleratorPort:service];
            if (!state->device) {
                piano::direct::record_failure(piano::direct::FailureReason::device_open_failed,
                                              "op=open_direct cause=device_init_failed");
                return nil;
            }
            gDirectDeviceState = state.release();
            const char* timing = std::getenv("PIANO_DIRECT_GPU_TIMING");
            if (timing && (!strcmp(timing, "1") || !strcmp(timing, "2")))
                std::atexit([] { gDirectDeviceState->backend->compute->report_gpu_timing(); });
            const char* stats = std::getenv("PIANO_METAL_DIRECT_STATS");
            gDirectDeviceState->statsEnabled = stats && strcmp(stats, "1") == 0;
            if (gDirectDeviceState->statsEnabled) {
                std::atexit([] {
                    const auto& state = *gDirectDeviceState;
                    if (const auto profile = state.backend->compute->try_compute_stats()) {
                        const auto& p = *profile;
                        fprintf(stderr, "native-metal compute: fence_waits=%llu busy_retries=%llu peak_in_flight=%u "
                            "import_publish_bytes=%llu import_acquire_bytes=%llu publish_us=%llu acquire_us=%llu "
                            "submit_us=%llu wait_us=%llu longest_wait_us=%llu longest_wait_tag=%u\n",
                            (unsigned long long)p.fence_waits, (unsigned long long)p.queue.backpressure,
                            p.queue.peak_in_flight, (unsigned long long)p.published_bytes, (unsigned long long)p.acquired_bytes,
                            (unsigned long long)(p.publish_ns / 1000), (unsigned long long)(p.acquire_ns / 1000),
                            (unsigned long long)(p.submit_ns / 1000), (unsigned long long)(p.wait_ns / 1000),
                            (unsigned long long)(p.longest_wait_ns / 1000), p.longest_wait_tag);
                    }
                    fprintf(stderr, "native-metal backing: metal_allocations=%llu metal_imports=%llu heap_bindings=%llu heap_views=%llu\n",
                        (unsigned long long)state.metalAllocations.load(), (unsigned long long)state.metalImports.load(),
                        (unsigned long long)state.heapBindings.load(), (unsigned long long)state.heapViews.load());
                    const auto cache = state.backend->compute->shader_cache_stats();
                    const auto graphics = render::unwrap(state.backend->render).try_cache_stats();
                    char failures[1024];
                    piano::direct::format_failure_stats(failures, sizeof(failures));
                    fprintf(stderr, "native-metal direct: device=\"Piano A830 Direct\" class=NAMDirectDevice "
                        "compiled_pipelines=%llu command_buffers=%llu batched_command_buffers=%llu "
                        "compute_submits=%llu native_dispatches=%llu native_blits=%llu "
                        "binding_requests=%llu binding_creations=%llu command_buffer_errors=%u pipeline_errors=%u "
                        "cache_hits=%llu cache_misses=%llu %s\n",
                        (unsigned long long)state.compiledPipelines.load(), (unsigned long long)state.commandBuffers.load(),
                        (unsigned long long)state.batchedCommandBuffers.load(), (unsigned long long)state.computeSubmits.load(),
                        (unsigned long long)state.nativeDispatches.load(), (unsigned long long)state.nativeBlits.load(),
                        (unsigned long long)state.bindingRequests.load(), (unsigned long long)state.bindingCreations.load(),
                        state.reportedErrors.load(), state.pipelineErrors.load(),
                        (unsigned long long)(cache.hits + graphics.hits),
                        (unsigned long long)(cache.misses + graphics.compilations),
                        failures);
                });
            }
            startScanout();
            return gDirectDeviceState->device;
        } catch (const std::exception& error) {
            char detail[256];
            std::snprintf(detail, sizeof(detail), "op=open_direct detail=%.210s", error.what());
            piano::direct::record_failure(piano::direct::FailureReason::device_open_failed, detail);
            fprintf(stderr, "native-metal direct: cannot open the accelerator: %s\n", error.what());
            return nil;
        }
    }
}
