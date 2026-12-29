/* SPDX-License-Identifier: MIT AND BSD-2-Clause-Patent */
// The shaders and scenes follow tests/metal/conformance/cases/IndirectCommands.mm of yzddmr6/onepluspad-2pro-macos
// 8ba1bacd308cd8c9f370867ffa0f331450a854c4, Copyright (c) 2026 yzddmr6 and contributors (UPSTREAM.md).
// The five indirect-commands.* conformance programs (tooling/conformance/direct-metal/cases/IndirectCommands.mm) as the
// kernel receives them, for c179/direct/test-bundle-host.sh. The mock runs no shaders: at a dispatch the case writes the
// records the translated kernel writes. A vertex function that encodes commands (WebKit's render bundles) has no such
// moment, so its records are there before the pass: written with other counts in Metal's arguments, which only the
// CPU reads, than in the command processor's operands. What is drawn says who read them.
// Before: the pass that writes its commands ended at the execute call and the CPU waited for it (renders + 2).

namespace dm238Fixture {

const char* const source = R"(#include <metal_stdlib>
using namespace metal;
struct Commands { command_buffer list [[id(0)]]; };
kernel void encodeRange(uint at [[thread_position_in_grid]], device Commands& commands [[buffer(0)]], device uint* numbers [[buffer(1)]]) {
    render_command command(commands.list, at);
    command.reset();
    if (at % 5 == 0) return;
    command.set_vertex_buffer(numbers + at, 0);
    command.draw_primitives(primitive_type::triangle_strip, 0, 4, 1, at);
}
vertex float4 encodeInPass(uint at [[vertex_id]], device Commands& commands [[buffer(0)]], const device ushort* narrow [[buffer(1)]],
                           const device uint* wide [[buffer(2)]]) {
    render_command command(commands.list, at);
    if (at % 5 == 0) command.reset();
    else if (at % 2) command.draw_indexed_primitives(primitive_type::triangle_strip, 4, narrow + 2, 1, 4, at);
    else command.draw_indexed_primitives(primitive_type::triangle_strip, 4, wide + 2, 1, 4, at);
    return float4(2, 2, 0, 1); // outside the view
}
fragment float4 nothing() { return 0; }
vertex float4 tile(uint id [[vertex_id]], constant uint& number [[buffer(0)]]) { return float4(id, number, 0, 1); }
fragment float4 f(constant float& value [[buffer(0)]]) { return value; }
fragment float4 g(constant float& value [[buffer(0)]]) { return -value; }
kernel void chain(device uint* words [[buffer(0)]], uint at [[thread_position_in_grid]]) { words[at] += 1; }
)";

struct Model {
    uint64_t records = 0;
    std::function<void(DirectICBHeader&, DirectICBRecord*)> encode;
    unsigned encodes = 0;
    std::vector<uint32_t> groups;
} model;

void complete(const detail::MockDispatch& dispatch)
{
    if (dispatch.blit)
        return;
    const auto records = std::ranges::find(dispatch.residents, model.records, &detail::MockDispatch::Resident::guest);
    if (!model.records || records == dispatch.residents.end()) {
        model.groups.push_back(dispatch.groups[0]);
        return;
    }
    auto* header = reinterpret_cast<DirectICBHeader*>(const_cast<std::byte*>(records->bytes.data()));
    model.encode(*header, reinterpret_cast<DirectICBRecord*>(header + 1));
    ++model.encodes;
}

std::vector<uint32_t> drawnVertices()
{
    const auto draws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
    std::vector<DirectHostKernelDraw> found(512);
    found.resize(std::min(draws(found.data(), found.size()), found.size()));
    std::vector<uint32_t> vertices;
    for (const auto& draw : found)
        vertices.push_back(draw.vertices);
    return vertices;
}

} // namespace dm238Fixture

static void dm238(id<MTLDevice> device, char**)
{
    using namespace dm238Fixture;
    using Vertices = std::vector<uint32_t>;
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@(source) options:nil error:&error];
    require(library, error.localizedDescription.UTF8String ?: "dm238 shaders");
    const auto kernel = [&](NSString* name) {
        auto* desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = [library newFunctionWithName:name];
        desc.supportIndirectCommandBuffers = YES;
        auto state = [device newComputePipelineStateWithDescriptor:desc options:0 reflection:nil error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm238 compute pipeline");
        return state;
    };
    const auto render = [&](NSString* vertex, NSString* fragment) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:vertex];
        desc.fragmentFunction = [library newFunctionWithName:fragment];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        desc.supportIndirectCommandBuffers = YES;
        auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm238 render pipeline");
        return state;
    };
    const std::array states{render(@"tile", @"f"), render(@"tile", @"g")};
    auto encodeInPass = render(@"encodeInPass", @"nothing");
    auto encodeRange = kernel(@"encodeRange"), chain = kernel(@"chain");
    auto queue = [device newCommandQueue];
    const auto texture = [&](MTLPixelFormat format, MTLStorageMode storage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:64 height:64 mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget;
        desc.storageMode = storage;
        return [device newTextureWithDescriptor:desc];
    };
    auto target = texture(MTLPixelFormatBGRA8Unorm, MTLStorageModeShared);
    auto depth = texture(MTLPixelFormatDepth32Float, MTLStorageModeMemoryless);
    auto numbers = [device newBufferWithLength:4096 options:shared];
    const uint16_t narrowIndices[] = {9, 9, 0, 1, 2, 3};
    const uint32_t wideIndices[] = {9, 9, 0, 1, 2, 3};
    auto narrow = [device newBufferWithBytes:narrowIndices length:sizeof(narrowIndices) options:shared];
    auto wide = [device newBufferWithBytes:wideIndices length:sizeof(wideIndices) options:shared];

    const auto commandsOf = [&](MTLIndirectCommandType types, NSUInteger count, bool pipelines, bool buffers, MTLStorageMode storage) {
        auto* desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = types;
        desc.inheritPipelineState = pipelines;
        desc.inheritBuffers = buffers;
        desc.maxVertexBufferBindCount = 2;
        desc.maxFragmentBufferBindCount = 1;
        desc.maxKernelBufferBindCount = 1;
        auto icb = [device newIndirectCommandBufferWithDescriptor:desc maxCommandCount:count
                                                          options:MTLResourceOptions(storage << MTLResourceStorageModeShift)];
        require(icb && icb.size == count, "dm238 indirect command buffer");
        return icb;
    };
    const auto argumentsOf = [&](NSString* function, id<MTLIndirectCommandBuffer> icb) {
        auto encoder = [[library newFunctionWithName:function] newArgumentEncoderWithBufferIndex:0];
        auto arguments = [device newBufferWithLength:encoder.encodedLength options:shared];
        [encoder setArgumentBuffer:arguments offset:0];
        [encoder setIndirectCommandBuffer:icb atIndex:0];
        return arguments;
    };
    // One pass; answers what it drew, and that it was one render submission.
    const auto draws = [&](id<MTLCommandBuffer> commands, unsigned passes, const char* what, void (^encode)(id<MTLRenderCommandEncoder>)) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        const auto record = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
        const auto before = readStats();
        record(true);
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder useResource:numbers usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [encoder useResource:narrow usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [encoder useResource:wide usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        encode(encoder);
        [encoder endEncoding];
        finish(commands);
        const auto found = drawnVertices();
        record(false);
        const auto renders = readStats().renders - before.renders;
        if (renders != passes)
            std::printf("dm-238: %s took %u render submissions\n", what, unsigned(renders));
        require(renders == passes, what);
        return found;
    };
    const auto strips = MTLPrimitiveTypeTriangleStrip;
    symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion")(complete);

    // indirect-commands.draws-from-the-cpu
    {
        auto icb = commandsOf(MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed, 64, false, false, MTLStorageModeShared);
        for (NSUInteger i = 0; i < 64; ++i) {
            auto command = [icb indirectRenderCommandAtIndex:i];
            [command setRenderPipelineState:states[0]];
            [command setVertexBuffer:numbers offset:i * 4 atIndex:0];
            [command setFragmentBuffer:numbers offset:i * 4 atIndex:0];
            if (i % 2)
                [command drawPrimitives:strips vertexStart:0 vertexCount:100 + i instanceCount:1 baseInstance:i];
            else
                [command drawIndexedPrimitives:strips indexCount:4 indexType:MTLIndexTypeUInt16 indexBuffer:narrow
                             indexBufferOffset:4 instanceCount:1 baseVertex:0 baseInstance:i];
        }
        [[icb indirectRenderCommandAtIndex:20] reset];
        [icb resetWithRange:NSMakeRange(40, 3)];
        const auto found = draws([queue commandBuffer], 1, "commands of the CPU take one pass", ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 10)];
            [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(12, 50)];
        });
        Vertices want;
        for (uint32_t i = 0; i < 62; ++i)
            if (i != 10 && i != 11 && i != 20 && (i < 40 || i > 42))
                want.push_back(i % 2 ? 100 + i : 4);
        require(found == want, "indirect-commands.draws-from-the-cpu: two ranges without the reset commands");
    }

    // indirect-commands.draws-from-the-gpu: a kernel's commands, optimized, and the range to run in a buffer.
    {
        auto icb = commandsOf(MTLIndirectCommandTypeDraw, 80, true, false, MTLStorageModePrivate);
        auto arguments = argumentsOf(@"encodeRange", icb);
        auto range = [device newBufferWithLength:16 options:shared];
        model = {.records = directICBRecordsAddress(icb.gpuResourceID._impl)};
        model.encode = [&](DirectICBHeader& header, DirectICBRecord* record) {
            require(header.capacity == 80, "the kernel finds the whole buffer");
            for (uint32_t i = 0; i < 80; ++i) {
                record[i] = {};
                if (i % 5 == 0)
                    continue;
                record[i].buffers[1][0] = {numbers.gpuAddress + 4 * i, UINT64_MAX};
                record[i].action = DirectICBAction::draw;
                const uint32_t draw[] = {MTLPrimitiveTypeTriangleStrip, 0, 200 + i, 1, i};
                std::ranges::copy(draw, record[i].arguments);
            }
            const MTLIndirectCommandBufferExecutionRange run{19, 50};
            std::memcpy(static_cast<std::byte*>(range.contents) + 8, &run, sizeof(run));
        };
        auto commands = [queue commandBuffer];
        auto encoding = [commands computeCommandEncoder];
        [encoding setComputePipelineState:encodeRange];
        [encoding setBuffer:arguments offset:0 atIndex:0];
        [encoding setBuffer:numbers offset:0 atIndex:1];
        [encoding useResource:icb usage:MTLResourceUsageWrite];
        [encoding useResource:range usage:MTLResourceUsageWrite];
        [encoding dispatchThreads:MTLSizeMake(80, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [encoding endEncoding];
        auto optimizing = [commands blitCommandEncoder];
        [optimizing optimizeIndirectCommandBuffer:icb withRange:NSMakeRange(0, 80)];
        [optimizing endEncoding];
        const auto found = draws(commands, 1, "commands of a kernel take one pass", ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:states[0]];
            [encoder setFragmentBuffer:numbers offset:0 atIndex:0];
            [encoder executeCommandsInBuffer:icb indirectBuffer:range indirectBufferOffset:8];
        });
        Vertices want;
        for (uint32_t i = 19; i < 69; ++i)
            if (i % 5)
                want.push_back(200 + i);
        require(model.encodes == 1 && found == want, "indirect-commands.draws-from-the-gpu: the range the kernel wrote");
    }

    // indirect-commands.draws-from-the-pass: the CPU sets pipelines and buffers, a vertex function of the pass the draws.
    {
        auto icb = commandsOf(MTLIndirectCommandTypeDrawIndexed, 64, false, false, MTLStorageModeShared);
        auto arguments = argumentsOf(@"encodeInPass", icb);
        for (NSUInteger i = 0; i < 64; ++i) {
            auto command = [icb indirectRenderCommandAtIndex:i];
            [command setRenderPipelineState:states[i / 3 % 2]];
            [command setVertexBuffer:numbers offset:i * 4 atIndex:0];
            [command setFragmentBuffer:numbers offset:i * 4 atIndex:0];
        }
        for (const uint32_t frame : {0u, 1u}) { // The second frame's commands replace the first's.
            model = {.records = directICBRecordsAddress(icb.gpuResourceID._impl)};
            model.encode = [&](DirectICBHeader&, DirectICBRecord* record) {
                for (uint32_t i = 0; i < 64; ++i) {
                    auto& r = record[i];
                    if (i % 5 == frame) {
                        r = {};
                        continue;
                    }
                    const bool small = i % 2;
                    const uint64_t indices = small ? narrow.gpuAddress + 4 : wide.gpuAddress + 8;
                    r.action = DirectICBAction::draw_indexed;
                    // Metal's arguments ask for 1000 indices more than the command processor's operands.
                    const uint32_t draw[] = {MTLPrimitiveTypeTriangleStrip, 1000 + i % 4, small ? 0u : 1u, 1,
                                             uint32_t(indices), uint32_t(indices >> 32), 4, i};
                    std::ranges::copy(draw, r.arguments);
                    directICBEncodeDraw(r, MTLPrimitiveTypeTriangleStrip, i % 4, 1, 4, i, small ? 2 : 4, indices, small ? 8 : 16);
                }
            };
            auto commands = [queue commandBuffer];
            auto writing = [commands computeCommandEncoder]; // Where the callback stands in for the vertex function.
            [writing setComputePipelineState:encodeRange];
            [writing setBuffer:arguments offset:0 atIndex:0];
            [writing setBuffer:numbers offset:0 atIndex:1];
            [writing useResource:icb usage:MTLResourceUsageWrite];
            [writing dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [writing endEncoding];
            [commands commit]; // The fake kernel reads a job's draws as it takes the job, before the callback of an IB in it.
            commands = [queue commandBuffer];
            const NSRange ranges[] = {NSMakeRange(0, 20), NSMakeRange(30, 34)};
            const NSRange* run = ranges;
            const auto found = draws(commands, 1, "a pass that writes its commands is not split", ^(id<MTLRenderCommandEncoder> encoder) {
                [encoder setRenderPipelineState:encodeInPass];
                [encoder setVertexBuffer:arguments offset:0 atIndex:0];
                [encoder setVertexBuffer:narrow offset:0 atIndex:1];
                [encoder setVertexBuffer:wide offset:0 atIndex:2];
                [encoder useResource:icb usage:MTLResourceUsageRead | MTLResourceUsageWrite stages:MTLRenderStageVertex];
                [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:64];
                [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageVertex
                                   beforeStages:MTLRenderStageVertex];
                [encoder executeCommandsInBuffer:icb withRange:run[0]];
                [encoder executeCommandsInBuffer:icb withRange:run[1]];
                [encoder setRenderPipelineState:states[0]];
                [encoder setVertexBuffer:numbers offset:0 atIndex:0];
                [encoder setFragmentBuffer:numbers offset:0 atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:33];
            });
            Vertices want{64};
            for (const auto& range : ranges)
                for (uint32_t i = uint32_t(range.location); i < NSMaxRange(range); ++i)
                    if (i % 5 != frame && i % 4)
                        want.push_back(i % 4);
            want.push_back(33);
            require(found == want, "indirect-commands.draws-from-the-pass: the GPU's operands, two pipelines, in order");
        }
    }

    // indirect-commands.copies-and-resets, and the copies as a pass that writes them again draws them.
    for (const bool inherits : {false, true}) {
        const auto make = [&](NSUInteger count, MTLStorageMode storage) {
            return commandsOf(MTLIndirectCommandTypeDraw, count, inherits, inherits, storage);
        };
        auto written = make(64, MTLStorageModeShared), copied = make(70, MTLStorageModePrivate);
        for (NSUInteger i = 0; i < 64; ++i) {
            auto command = [written indirectRenderCommandAtIndex:i];
            if (!inherits) {
                [command setRenderPipelineState:states[i % 2]];
                [command setVertexBuffer:numbers offset:i * 4 atIndex:0];
                [command setFragmentBuffer:numbers offset:i * 4 atIndex:0];
            }
            [command drawPrimitives:strips vertexStart:0 vertexCount:100 + i instanceCount:1 baseInstance:i];
        }
        auto arguments = argumentsOf(@"encodeInPass", copied);
        for (const bool writes : {false, true}) {
            model = {};
            auto commands = [queue commandBuffer];
            auto copying = [commands blitCommandEncoder];
            [copying resetCommandsInBuffer:copied withRange:NSMakeRange(0, 70)];
            [copying resetCommandsInBuffer:written withRange:NSMakeRange(20, 3)];
            [copying copyIndirectCommandBuffer:written sourceRange:NSMakeRange(8, 56) destination:copied destinationIndex:3];
            [copying resetCommandsInBuffer:copied withRange:NSMakeRange(33, 2)];
            [copying endEncoding];
            const auto found = draws(commands, 1, "copied commands take one pass", ^(id<MTLRenderCommandEncoder> encoder) {
                if (writes) {
                    [encoder setRenderPipelineState:encodeInPass];
                    [encoder setVertexBuffer:arguments offset:0 atIndex:0];
                    [encoder setVertexBuffer:narrow offset:0 atIndex:1];
                    [encoder setVertexBuffer:wide offset:0 atIndex:2];
                    [encoder useResource:copied usage:MTLResourceUsageWrite stages:MTLRenderStageVertex];
                    [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
                }
                [encoder setRenderPipelineState:states[0]];
                [encoder setVertexBuffer:numbers offset:0 atIndex:0];
                [encoder setFragmentBuffer:numbers offset:8 atIndex:0];
                [encoder executeCommandsInBuffer:copied withRange:NSMakeRange(0, 70)];
                [encoder drawPrimitives:strips vertexStart:0 vertexCount:4];
            });
            Vertices want;
            if (writes)
                want.push_back(1);
            for (uint32_t i = 3; i < 59; ++i)
                if (const uint32_t from = i + 5; (from < 20 || from > 22) && i != 33 && i != 34)
                    want.push_back(100 + from);
            want.push_back(4);
            require(found == want, "indirect-commands.copies-and-resets: a copy has its draw, a reset command none");
        }
    }

    // indirect-commands.dispatches: compute commands run as before.
    {
        auto icb = commandsOf(MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads, 6, false,
                              false, MTLStorageModeShared);
        for (NSUInteger i = 0; i < 6; ++i) {
            auto command = [icb indirectComputeCommandAtIndex:i];
            [command setComputePipelineState:chain];
            [command setKernelBuffer:numbers offset:0 atIndex:0];
            [command setBarrier];
            if (i % 2)
                [command concurrentDispatchThreads:MTLSizeMake(640 + 64 * i, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            else
                [command concurrentDispatchThreadgroups:MTLSizeMake(20 + i, 1, 1) threadsPerThreadgroup:MTLSizeMake(50, 1, 1)];
        }
        model = {};
        auto commands = [queue commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        [encoder useResource:numbers usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 6)];
        [encoder endEncoding];
        finish(commands);
        require(model.groups == std::vector<uint32_t>{20, 11, 22, 13, 24, 15}, "indirect-commands.dispatches: every command, in order");
    }
    symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion")(nullptr);
    model = {};
    std::puts("dm-238: the five indirect-commands programs run, one render submission for each pass");
}
