/* SPDX-License-Identifier: MIT */
// dm-197: a render pass makes its declared-resource sets at the first useResource, and a heap describes a texture only
// when it refuses one. The declaration must still reach the replay whenever it comes in the pass, and the refusal must
// still name the heap's state. What shows a declaration on the host is its copy: a linear IOSurface whose pitch the
// sampler cannot take, reached through an argument buffer, is repacked before the pass if and only if it is declared.

static void dm197(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [shaders newFunctionWithName:@"quad_vs"];
    desc.fragmentFunction = [shaders newFunctionWithName:@"indirect_fs"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto* layout = [MTLVertexDescriptor new];
    layout.attributes[0].format = MTLVertexFormatFloat4;
    layout.attributes[3].format = MTLVertexFormatFloat2;
    layout.attributes[3].offset = 16;
    layout.layouts[0].stride = sizeof(Vertex);
    desc.vertexDescriptor = layout;
    NSError* error = nil;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    require(pipeline != nil, "dm197 pipeline");

    auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:64 height:32 mipmapped:NO];
    spec.usage = MTLTextureUsageRenderTarget;
    spec.storageMode = MTLStorageModePrivate;
    auto target = [device newTextureWithDescriptor:spec];
    spec.usage = MTLTextureUsageShaderRead;
    auto plain = [device newTextureWithDescriptor:spec];
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @17, (id)kIOSurfaceHeight: @5, (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @80, (id)kIOSurfaceAllocSize: @(80 * 5),
        (id)kIOSurfacePixelFormat: @(uint32_t('BGRA')),
    });
    require(surface && IOSurfaceGetBytesPerRow(surface) == 80, "dm197 80-byte-pitch surface");
    auto* narrow = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:17 height:5 mipmapped:NO];
    narrow.usage = MTLTextureUsageShaderRead;
    auto repacked = [device newTextureWithDescriptor:narrow iosurface:surface plane:0];
    auto* state = [MTLSamplerDescriptor new];
    state.supportArgumentBuffers = YES;
    id<MTLSamplerState> __attribute__((objc_precise_lifetime)) sampler = [device newSamplerStateWithDescriptor:state];
    require(target && plain && repacked && sampler, "dm197 resources");
    auto args = [desc.fragmentFunction newArgumentEncoderWithBufferIndex:4];
    auto data = [device newBufferWithLength:args.encodedLength options:shared];
    [args setArgumentBuffer:data offset:0];
    [args setTexture:repacked atIndex:0];
    [args setSamplerState:sampler atIndex:1];
    *static_cast<float*>([args constantDataAtIndex:2]) = 1;
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto queue = [device newCommandQueue];

    // Jobs with a copy that one pass of two draws makes.
    const auto copies = [&](void (^before)(id<MTLRenderCommandEncoder>), void (^between)(id<MTLRenderCommandEncoder>)) {
        const auto start = readStats();
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto commands = [queue commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        const std::array<float, 4> offset{};
        if (before)
            before(encoder);
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
        [encoder setFragmentBuffer:data offset:0 atIndex:4];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        if (between)
            between(encoder);
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(commands);
        const auto end = readStats();
        require(end.renders == start.renders + 1, "dm197 one render pass");
        return end.blits - start.blits;
    };
    const auto declare = ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder useResource:repacked usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    };
    const auto other = ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder useResource:plain usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    };
    require(copies(nil, nil) == 0, "dm197 a pass that declares nothing makes no copy");
    require(copies(declare, nil) == 1, "dm197 a declaration before everything else reaches the pass");
    require(copies(nil, declare) == 1, "dm197 a declaration after the first draw reaches the pass");
    require(copies(other, nil) == 0, "dm197 another texture's declaration makes no copy");
    require(copies(other, declare) == 1, "dm197 a second declaration joins the first");
    require(copies(nil, nil) == 0, "dm197 a declaration ends with its pass");
    CFRelease(surface);

    // A misaligned explicit offset is refused with the heap's state in the line.
    auto* heapDesc = [MTLHeapDescriptor new];
    heapDesc.type = MTLHeapTypePlacement;
    heapDesc.storageMode = MTLStorageModePrivate;
    heapDesc.size = 1 << 20;
    auto heap = [device newHeapWithDescriptor:heapDesc];
    require(heap != nil, "dm197 placement heap");
    std::string log;
    {
        dm185Fixture::StderrCapture capture;
        require([heap newTextureWithDescriptor:spec offset:100] == nil, "dm197 a misaligned offset is refused");
        log = capture.str();
    }
    for (const char* part : {"op=heap_newTexture_atOffset", "width=64 height=32", "heap_size=1048576 offset=100",
                             "heap_used=0", "heap_largest_free=1048576", "detail=Direct heap texture placement does not fit"})
        require(log.find(part) != std::string::npos, part);
    puts("dm-197-pass-declarations: declarations first, late, second and none, and a described heap refusal");
}
