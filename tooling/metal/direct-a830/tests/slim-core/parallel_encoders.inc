/* SPDX-License-Identifier: MIT */
// One render pass recorded by several threads (MTLParallelRenderCommandEncoder): the stream has to draw in the order
// the encoders were made, and each encoder starts with Metal's defaults, not with what the one before it set.
namespace parallelEncoders {

const char* const kSource =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "vertex float4 corner(uint i [[vertex_id]]) { return float4(i % 3 == 1 ? 3 : -1, i % 3 == 2 ? 3 : -1, 0, 1); }\n"
    "fragment float4 red() { return float4(1, 0, 0, 1); }\n";

// The number of failures.
unsigned run(id<MTLDevice> device)
{
    using glMixed::check;
    constexpr unsigned kParts = 6, kSize = 64;
    unsigned failures = 0;
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:@(kSource) options:nil error:&error];
    auto* pipelineDescriptor = [MTLRenderPipelineDescriptor new];
    pipelineDescriptor.vertexFunction = [library newFunctionWithName:@"corner"];
    pipelineDescriptor.fragmentFunction = [library newFunctionWithName:@"red"];
    pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&error];
    require(pipeline != nil, "parallel-encoders: pipeline");
    auto* targetDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:kSize height:kSize mipmapped:NO];
    targetDescriptor.usage = MTLTextureUsageRenderTarget;
    targetDescriptor.storageMode = MTLStorageModePrivate;
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [device newTextureWithDescriptor:targetDescriptor];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;

    const size_t start = glMixed::recorded();
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    id<MTLParallelRenderCommandEncoder> parallel = [commands parallelRenderCommandEncoderWithDescriptor:pass];
    check(parallel != nil, "a command buffer makes a parallel render encoder", failures);
    if (parallel) {
        NSMutableArray<id<MTLRenderCommandEncoder>>* encoders = [NSMutableArray array];
        for (unsigned i = 0; i < kParts; ++i)
            [encoders addObject:[parallel renderCommandEncoder]];
        // The last one is filled first, and each waits for the one after it: the order is not a matter of timing.
        NSMutableArray<dispatch_semaphore_t>* filled = [NSMutableArray array];
        for (unsigned i = 0; i <= kParts; ++i)
            [filled addObject:dispatch_semaphore_create(0)];
        dispatch_semaphore_signal(filled[kParts]);
        dispatch_apply(kParts, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
            dispatch_semaphore_wait(filled[i + 1], DISPATCH_TIME_FOREVER);
            id<MTLRenderCommandEncoder> encoder = encoders[i];
            [encoder setRenderPipelineState:pipeline];
            if (i & 1) {
                [encoder setScissorRect:{8, 8, 8, 8}];
                [encoder setViewport:{0, 0, 16, 16, 0, 1}];
            }
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 * (i + 1)];
            [encoder endEncoding];
            dispatch_semaphore_signal(filled[i]);
        });
        [parallel setColorStoreAction:MTLStoreActionStore atIndex:0];
        [parallel endEncoding];
    }
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.error)
        printf("     %s\n", commands.error.localizedDescription.UTF8String);
    if (parallel) {
        const glMixed::Walk walk(start);
        check(commands.status == MTLCommandBufferStatusCompleted && !commands.error, "its command buffer completes", failures);
        bool order = walk.draws.size() == kParts, state = order, target = order;
        for (unsigned i = 0; order && i < kParts; ++i)
            order = walk.draws[i].vertices == 3 * (i + 1);
        for (unsigned i = 0; state && i < kParts; ++i) {
            const auto& draw = walk.draws[i];
            const uint32_t last = (i & 1 ? 15 : kSize - 1) * 0x10001u, first = (i & 1 ? 8 : 0) * 0x10001u;
            const float centre = i & 1 ? 8 : kSize / 2;
            state = draw.reg(0x8240) == first && draw.reg(0x8241) == last &&       // GRAS_SC_SCREEN_SCISSOR[0]
                    std::bit_cast<float>(draw.reg(0x82d0)) == centre;              // GRAS_CL_VIEWPORT[0].XOFFSET
        }
        for (const auto& draw : walk.draws)
            target = target && draw.reg(0x8825) == walk.draws[0].reg(0x8825) && draw.reg(0x8826) == walk.draws[0].reg(0x8826);
        check(order, "the draws come in the order the encoders were made", failures);
        check(state, "each encoder starts with the pass's own viewport and scissor", failures);
        check(target, "all of them reach the pass's target", failures);
    }
    printf("parallel-encoders: %u failure(s)\n", failures);
    return failures;
}

} // namespace parallelEncoders
