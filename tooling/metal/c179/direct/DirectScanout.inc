/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "NativeGOPWire.h"
#include "render/DirectScanoutPresenter.hpp"
#include <dlfcn.h>
#include <IOKit/IOMapTypes.h>

namespace {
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

// The actual texture layout, including any padded rows, is the wire contract.
// Never infer it from the source's fourcc, plane count or allocation length.
NGPImage scanoutLayout(const tex::TextureLayout& image)
{
    const auto& m = image.mips().front();
    if (m.mode != tex::LayoutMode::ubwc || !m.flag_slice_bytes || image.spec().mutable_format)
        throw std::invalid_argument("missing UBWC image");
    return {0x0500000000000001ull, m.offset, m.row_pitch, m.slice_bytes,
            m.flag_offset, m.flag_pitch, m.flag_slice_bytes};
}

bool sameScanoutLayout(const NGPImage& a, const NGPImage& b)
{
    return a.modifier == b.modifier && a.offset == b.offset && a.pitch == b.pitch && a.bytes == b.bytes &&
           a.flagsOffset == b.flagsOffset && a.flagsPitch == b.flagsPitch && a.flagsBytes == b.flagsBytes;
}

// Called on the wait thread, never from the queue that executes the blit.
// Each product is a fresh IOSurface. Once published it has no further writer,
// even after a timeout, an unanswered flush, a flip during capture or wake.
NAMDirectBuffer* convertScanout(const NGPSource& input, NGPProduced& out, id<MTLDevice> device)
{
    const auto& f = input.frame;
    const bool encode = f.format == NGP_ENCODE_BGRA;
    if (!device || !f.address || !f.bytes || f.address % gpuPage || f.bytes % gpuPage ||
        f.address > UINTPTR_MAX - f.bytes || !f.width || !f.height)
        return nil;
    tex::TextureSpec spec{};
    spec.format = tex::Format::bgra8_unorm;
    spec.width = f.width;
    spec.height = f.height;
    spec.mode = tex::LayoutMode::ubwc;
    auto image = tex::TextureLayout::create(spec);
    const auto compressed = scanoutLayout(image);
    const uint64_t pitch = encode ? f.stride : uint64_t(f.width) * 4;
    if (pitch < uint64_t(f.width) * 4 || pitch > UINT32_MAX ||
        (encode ? (pitch > f.bytes && f.height > 1) || uint64_t(f.width) * 4 > f.bytes ||
                  f.height - 1 > (f.bytes - uint64_t(f.width) * 4) / pitch :
         (!sameScanoutLayout(input.layout, compressed) || image.size_bytes() > f.bytes)))
        return nil;
    const uint64_t length = encode ? image.size_bytes() : f.height * pitch;
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(__bridge NSString*)kIOSurfaceAllocSize: @(length)});
    if (!surface) return nil;
    auto* bytes = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
    if (!bytes || IOSurfaceGetAllocSize(surface) < length) {
        CFRelease(surface);
        return nil;
    }
    // Below coherence level 2, writable imports get their only cache clean at map time.
    if (encode) std::memset(bytes + compressed.flagsOffset, 0, compressed.flagsBytes);
    const char* error = nullptr;
    auto* product = importSurface(device, surface, error);
    CFRelease(surface);
    if (!product) return nil;
    // The linear side of Direct's transfer API is CPU-addressable. Only
    // the tiled side needs an Adreno import. Never cache a WAIT address.
    auto* address = reinterpret_cast<void*>(f.address);
    auto* tiles = product;
    if (!encode) {
        tiles = [NAMDirectBuffer new];
        tiles.device = device;
        tiles.resourceOptions = MTLResourceStorageModeShared;
        tiles.length = f.bytes;
        tiles->backing = importMetal(address, f.bytes, 0, std::shared_ptr<const void>(address, [](const void*) {}));
    }
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:f.width height:f.height mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    auto* texture = metalTexture(device, desc, std::move(image), tiles, encode ? product->_iosurface : nullptr, 0, "scanout");
    if (!texture) return nil;
    const auto layout = scanoutLayout(*texture->layout);
    if (!sameScanoutLayout(compressed, layout)) return nil;
    auto transfer = tex::Transfer::region(*texture->layout, 0, 0, 0, 0, 0, f.width, f.height, 1, pitch, pitch * f.height);
    if (transfer.main.flag_bytes != layout.flagsBytes || transfer.backing_end() > tiles.length) return nil;
    transfer.aliased = true;
    auto& engine = render::unwrap(gDirectDeviceState->backend->render);
    const auto& storage = render::unwrap(tiles->backing.get());
    // Direct's UBWC upload can be staged. COMPLETE certifies retirement,
    // including the metadata writes. Readback resolves into the linear rows.
    engine.transfer_texture(transfer, storage, encode ? address : bytes, encode);
    engine.drain_if_used(storage);
    out.layout = encode ? layout : NGPImage{0, 0, pitch, length, 0, 0, 0};
    out.surfaceID = IOSurfaceGetID(product->_iosurface);
    out.done.status = kIOReturnSuccess;
    return product;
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

    for (;;) {
        @autoreleasepool {
            NGPSource input{};
            const NGPWait wait{500};
            size_t received = sizeof input;
            const auto status = io.call(directHandoffBase + NGP_METHOD_WAIT_SWAP, &wait, sizeof wait, &input, &received);
            if (status == kIOReturnTimeout)
                continue;
            if (status != kIOReturnSuccess || received < sizeof input.frame)
                return;
            const auto frame = input.frame;
            if (frame.format == NGP_ENCODE_BGRA || frame.format == NGP_DECODE_BGRA) {
                NGPProduced output{{frame.sequence, uint32_t(kIOReturnError), 0}, {}, 0, 0};
                __attribute__((objc_precise_lifetime)) NAMDirectBuffer* held = nil;
                try {
                    held = convertScanout(input, output, gDirectDeviceState->device);
                } catch (const std::exception& error) {
                    gDirectDeviceState->scanoutFence.observe(error);
                }
                (void)held;
                const auto done = io.send(directHandoffBase + NGP_METHOD_COMPLETE_SWAP, output);
                if (done != kIOReturnSuccess && done != kIOReturnNotFound) return;
                continue;
            }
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
                    delivered = mapping->transport->send(directHandoffBase + NGP_METHOD_COMPLETE_SWAP, done) == kIOReturnSuccess;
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
            if (io.send(directHandoffBase + NGP_METHOD_COMPLETE_SWAP, done) != kIOReturnSuccess)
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
                const auto status = gDirectDeviceState->backend->transport->query(directHandoffBase + NGP_METHOD_MODE, mode);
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
