/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "NativeGOPWire.h"
#include "render/DirectScanoutPresenter.hpp"
#include <dlfcn.h>
#include <IOKit/IOMapTypes.h>

namespace {
constexpr uint32_t handoffBase = 0x7000;
constexpr uint32_t scanoutMemory = 0x5343;
constexpr size_t gpuPage = 4096;

struct ScanoutMapping {
    std::shared_ptr<native::detail::Transport> transport;
    mach_vm_address_t address = 0;
    mach_vm_size_t length = 0;
    ~ScanoutMapping()
    {
        if (address)
            IOConnectUnmapMemory64(transport->connection(), scanoutMemory, mach_task_self(), address);
    }
};

NSData* scanoutKernels()
{
    Dl_info image{};
    if (!dladdr(reinterpret_cast<const void*>(&scanoutKernels), &image) || !image.dli_fname)
        return nil;
    NSString* executable = [[NSFileManager defaultManager] stringWithFileSystemRepresentation:image.dli_fname
                                      length:std::strlen(image.dli_fname)];
    NSString* contents = [executable.stringByDeletingLastPathComponent stringByDeletingLastPathComponent];
    return [NSData dataWithContentsOfFile:[contents stringByAppendingPathComponent:@"Resources/DirectScanoutKernels.metallib"]];
}

void serveScanout(const NGPMode& mode)
{
    if (mode.version < NGP_VERSION || mode.format != NGP_BGRX8888 || mode.width > UINT32_MAX ||
        mode.height > UINT32_MAX ||
        !native::present::rows_fit(mode.bytes, 0, mode.stride, mode.width * 4, mode.height))
        return;
    auto mapping = std::make_shared<ScanoutMapping>();
    mapping->transport = gDirectDeviceState->backend->transport;
    if (IOConnectMapMemory64(mapping->transport->connection(), scanoutMemory, mach_task_self(),
                             &mapping->address, &mapping->length, kIOMapAnywhere | kIOMapInhibitCache) != kIOReturnSuccess)
        return;
    NSData* kernels = scanoutKernels();
    if (!kernels.length || mapping->length < mode.bytes || mapping->length % gpuPage)
        return;

    std::shared_ptr<piano_render_buffer> storage;
    try {
        storage = importMetal(reinterpret_cast<void*>(mapping->address), mapping->length, 0, mapping);
    } catch (const std::exception& error) {
        fprintf(stderr, "native-metal direct: scanout import: %s\n", error.what());
        return;
    }
    auto& compute = *gDirectDeviceState->backend->compute;
    const auto target = render::unwrap(storage.get()).compute_binding(compute, false, false);
    const native::present::Scanout scanout{uint32_t(mode.width), uint32_t(mode.height), mode.stride, mode.bytes};
    auto presenter = std::make_shared<native::present::DirectScanoutPresenter>(compute,
        std::span(static_cast<const std::byte*>(kernels.bytes), size_t(kernels.length)));
    auto& io = *mapping->transport;

    // The kernel chooses the direct DPU flip before it offers a copy here.
    // Only offered frames enter this loop. The lease remains kernel-owned.
    for (;;) {
        @autoreleasepool {
            NGPSwap frame{};
            const auto status = io.request(handoffBase + NGP_METHOD_WAIT_SWAP, NGPWait{500}, frame);
            if (status == kIOReturnTimeout)
                continue;
            if (status != kIOReturnSuccess)
                return;
            const bool half = frame.format == NGP_RGBA16F_LINEAR || frame.format == NGP_RGBA16F_ENCODED;
            const native::present::Surface surface{
                half ? native::present::kFourccRgba16f : native::present::kFourccBgra8,
                frame.width, frame.height, 0, frame.stride, frame.bytes, 1,
                native::present::Layout::kLinear, frame.format == NGP_RGBA16F_ENCODED};
            const auto plan = native::present::plan(surface, scanout, {});
            IOReturn completed = kIOReturnBadArgument;
            if (plan.action != native::present::Action::kRefused && (half || frame.format == NGP_BGRX8888) &&
                frame.address && frame.bytes && !(frame.address % gpuPage) && !(frame.bytes % gpuPage)) {
                // Only the side that claims the frame may complete the lease.
                // An already running copy keeps its presenter and mapping
                // alive and sends COMPLETE_SWAP itself even if we time out.
                auto claimed = std::make_shared<std::atomic<bool>>(false);
                auto group = dispatch_group_create();
                __block bool delivered = false;
                dispatch_group_async(group, gDirectDeviceState->worker, ^{
                    if (claimed->exchange(true) || gDirectDeviceState->lost)
                        return;
                    IOReturn result = kIOReturnError;
                    try {
                        directResyncWork();
                        auto* pages = reinterpret_cast<void*>(frame.address);
                        // The display owns these pages through COMPLETE_SWAP.
                        auto source = importMetal(pages, frame.bytes, 0,
                            std::shared_ptr<const void>(pages, [](const void*) {}));
                        presenter->execute(plan, surface, {render::unwrap(source.get())}, target);
                        result = kIOReturnSuccess;
                    } catch (const std::exception& error) {
                        fprintf(stderr, "native-metal direct: scanout: %s\n", error.what());
                        gDirectDeviceState->scanoutFence.observe(error);
                        if (compute.lost())
                            directLoseDevice();
                        if (compute.has_unretired_work())
                            return;
                    }
                    const NGPComplete done{frame.sequence, uint32_t(result), 0};
                    delivered = mapping->transport->send(handoffBase + NGP_METHOD_COMPLETE_SWAP, done) == kIOReturnSuccess;
                });
                if (!dispatch_group_wait(group, directDeadline())) {
                    if (!delivered)
                        return;
                    continue;
                }
                gDirectDeviceState->scanoutWorker.timeout();
                if (claimed->exchange(true))
                    return;
                completed = kIOReturnTimeout;
            }
            const NGPComplete done{frame.sequence, uint32_t(completed), 0};
            if (io.send(handoffBase + NGP_METHOD_COMPLETE_SWAP, done) != kIOReturnSuccess)
                return;
        }
    }
}

void startScanout()
{
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        @autoreleasepool {
            try {
                NGPMode mode{};
                const auto status = gDirectDeviceState->backend->transport->query(handoffBase + NGP_METHOD_MODE, mode);
                if (status == kIOReturnSuccess)
                    serveScanout(mode);
                else if (status == kIOReturnNotReady)
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                                   dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ startScanout(); });
            } catch (const std::exception& error) {
                fprintf(stderr, "native-metal direct: leaving scanout handoff: %s\n", error.what());
            }
        }
    });
}
} // namespace
