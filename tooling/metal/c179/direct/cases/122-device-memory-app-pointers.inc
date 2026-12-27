/* SPDX-License-Identifier: MIT */
// dm-122: a call that copies from or to an app's pointer has to work for any memory. The pointer can be into a surface
// that is Device memory, where the unaligned accesses of memcpy fault (dm-121 has the surfaces themselves). The ranges
// here start at 4 or 8 modulo 16, and most end right before a page that is not mapped.

namespace dm122Fixture {

std::vector<std::byte> pattern(size_t bytes)
{
    std::vector<std::byte> out(bytes);
    for (size_t i = 0; i < bytes; ++i) out[i] = std::byte((i * 131 + (i >> 8)) & 0xff);
    return out;
}

template <class T> const T* place(const GuardedDeviceMemory& memory, const T& value, size_t gap)
{
    return reinterpret_cast<const T*>(memory.put_last(std::as_bytes(std::span(&value, 1)), gap));
}

template <class T> const T& ivar(id object, const char* name)
{
    auto variable = class_getInstanceVariable(object_getClass(object), name);
    require(variable != nullptr, name);
    return *reinterpret_cast<const T*>(static_cast<const char*>((__bridge const void*)object) + ivar_getOffset(variable));
}

id<MTLRenderCommandEncoder> renderEncoder(id<MTLDevice> device, id<MTLCommandBuffer> commands)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [device newTextureWithDescriptor:desc];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    return [commands renderCommandEncoderWithDescriptor:pass];
}

void renderBytes(id<MTLDevice> device, id<MTLCommandQueue> queue)
{
    GuardedDeviceMemory memory(8);
    auto commands = [queue commandBuffer];
    auto encoder = renderEncoder(device, commands);
    // The device's standing slabs take copies up to 64 KB, the last length gets a buffer of its own.
    for (const size_t length : {4, 28, 1020, 65532, 65548})
        for (const size_t gap : {0, 8}) {
            const auto source = pattern(length);
            const auto* client = memory.put_last(source, gap);
            [encoder setVertexBytes:client length:length atIndex:1];
            [encoder setFragmentBytes:client length:length atIndex:4];
            struct Bound { __unsafe_unretained id<MTLBuffer> buffer; uint64_t offset, rest; };   // DirectBufferEntry
            const auto& bound = ivar<std::array<std::array<Bound, buffer_slots>, 2>>(encoder, "_state");
            for (id<MTLBuffer> copy : {bound[0][1].buffer, bound[1][4].buffer})
                require(copy.length == length && !std::memcmp(copy.contents, source.data(), length), "dm122 render inline bytes");
        }
    [encoder endEncoding];
    finish(commands);
}

void computeBytes(id<MTLDevice> device, id<MTLCommandQueue> queue, const char* metallib)
{
    GuardedDeviceMemory memory;
    NSError* error = nil;
    auto pipeline = [device newComputePipelineStateWithFunction:[library(device, metallib) newFunctionWithName:@"gb_background_blur"]
                                                          error:&error];
    require(pipeline, error.localizedDescription.UTF8String ?: "dm122 compute pipeline");
    const auto source = pattern(1020);
    static std::vector<std::byte> seen;
    const auto completion = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    completion(+[](const detail::MockDispatch& dispatch) {
        const auto bytes = dispatch.arguments[0].bytes;
        seen.assign(bytes.begin(), bytes.end());
    });
    auto commands = [queue commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBytes:memory.put_last(source) length:source.size() atIndex:0];
    [encoder setBuffer:[device newBufferWithLength:4096 options:shared] offset:0 atIndex:1];
    const uint32_t width = 16;
    [encoder setBytes:place(memory, width, 4) length:sizeof(width) atIndex:4];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
    [encoder endEncoding];
    finish(commands);
    completion(nullptr);
    require(seen.size() >= source.size() && std::equal(source.begin(), source.end(), seen.begin()), "dm122 compute inline bytes");
}

void libraryData(id<MTLDevice> device, const char* path)
{
    NSData* file = [NSData dataWithContentsOfFile:@(path)];
    NSArray* names = library(device, path).functionNames;
    require(file.length && names.count, "dm122 metallib");
    GuardedDeviceMemory memory(file.length / getpagesize() + 2);
    const std::span<const std::byte> bytes(static_cast<const std::byte*>(file.bytes), file.length);
    for (const size_t gap : {size_t(0), 16 + 12 - file.length % 16}) {
        auto data = dispatch_data_create(memory.put_last(bytes, gap), file.length, nullptr, ^{});
        NSError* error = nil;
        auto copy = [device newLibraryWithData:data error:&error];
        require([copy.functionNames isEqual:names], error.localizedDescription.UTF8String ?: "dm122 library from an app's data");
    }
}

void viewports(id<MTLDevice> device, id<MTLCommandQueue> queue, const char* metallib)
{
    GuardedDeviceMemory memory;
    const auto record = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
    const auto draws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
    auto commands = [queue commandBuffer];
    auto encoder = renderEncoder(device, commands);
    [encoder setRenderPipelineState:renderPipeline(device, library(device, metallib), MTLPixelFormatBGRA8Unorm, false, false, false)];
    [encoder setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared] offset:0 atIndex:0];
    [encoder setViewports:place(memory, MTLViewport{8, 4, 40, 36, 0, 1}, 8) count:1];
    [encoder setScissorRects:place(memory, MTLScissorRect{12, 6, 20, 24}, 8) count:1];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    const std::array<MTLVertexAmplificationViewMapping, 2> views{{{0, 1}, {0, 2}}};
    [encoder setVertexAmplificationCount:2 viewMappings:place(memory, views, 4)->data()];
    struct Amplification { NSUInteger count; std::array<MTLVertexAmplificationViewMapping, 2> views; };
    const auto& kept = ivar<Amplification>(encoder, "_amplification");
    require(kept.count == 2 && !std::memcmp(&kept.views, &views, sizeof(views)), "dm122 view mappings");
    [encoder endEncoding];
    record(true);
    finish(commands);
    DirectHostKernelDraw draw{};
    require(draws(&draw, 1) >= 1, "dm122 draw");
    record(false);
    const int32_t scissor[]{12, 6, 20, 24};
    const float viewport[]{8, 40, 48, 4}; // x0, y0, x1, y1 with y downward
    require(!std::memcmp(draw.scissor, scissor, sizeof(scissor)) && !std::memcmp(draw.viewport, viewport, sizeof(viewport)),
            "dm122 viewport and scissor arrays");
}

void samplePositions(id<MTLDevice> device)
{
    GuardedDeviceMemory memory;
    for (const NSUInteger count : {1, 2, 4, 8}) {
        std::vector<MTLSamplePosition> positions(count);
        [device getDefaultSamplePositions:positions.data() count:count];
        const auto bytes = std::as_bytes(std::span(positions));
        auto* client = memory.end() - 4 - bytes.size();
        [device getDefaultSamplePositions:reinterpret_cast<MTLSamplePosition*>(client) count:count];
        require(positions[0].x > 0 && std::ranges::equal(memory.get(client, bytes.size()), bytes), "dm122 sample positions");
    }
}

} // namespace dm122Fixture

static void dm122(id<MTLDevice> device, char** argv)
{
    auto queue = [device newCommandQueue];
    dm122Fixture::renderBytes(device, queue);
    dm122Fixture::computeBytes(device, queue, argv[3]);
    dm122Fixture::libraryData(device, argv[2]);
    dm122Fixture::viewports(device, queue, argv[2]);
    dm122Fixture::samplePositions(device);
    puts("dm122: inline bytes, library data and state arrays from Device memory");
}
