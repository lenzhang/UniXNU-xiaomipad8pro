/* SPDX-License-Identifier: MIT */
// dm-197: indirect command buffers a shader encodes, and their execution in a render pass (Apple3: "Indirect command
// buffer rendering", "Indirect command buffer compute"). The mock runs no shaders: at the encoding dispatch the case
// writes the records that the translated kernel writes, where the kernel finds them (the resident range at
// records_address of the ID the argument buffer holds). The probes cap.family.icb-gpu.* run the shaders on a GPU.
// Before: render pipelines refused supportIndirectCommandBuffers, the render encoder had no executeCommandsInBuffer:
// and a kernel that encodes commands got no pipeline.

namespace dm197Fixture {

const char* const source = R"(#include <metal_stdlib>
using namespace metal;
struct Commands { command_buffer cmds [[id(0)]]; render_pipeline_state state [[id(1)]]; };
kernel void encodeDraws(uint i [[thread_position_in_grid]], device Commands& icb [[buffer(0)]], device float4* v [[buffer(1)]]) {
    render_command r(icb.cmds, i);
    r.set_render_pipeline_state(icb.state);
    r.set_vertex_buffer(v + 3 * i, 0);
    r.set_fragment_buffer(v, 0);
    r.draw_primitives(primitive_type::triangle, 0, 3 * (i + 1), 1, 0);
}
struct Dispatches { command_buffer cmds [[id(0)]]; compute_pipeline_state state [[id(1)]]; };
kernel void encodeDispatches(uint i [[thread_position_in_grid]], device Dispatches& icb [[buffer(0)]], device uint* v [[buffer(1)]]) {
    compute_command c(icb.cmds, i);
    c.set_compute_pipeline_state(icb.state);
    c.set_kernel_buffer(v + 4 * i, 0);
    c.concurrent_dispatch_threadgroups(uint3(i + 2, 1, 1), uint3(1, 1, 1));
}
kernel void leaf(device uint* v [[buffer(0)]], uint i [[thread_position_in_grid]]) { v[i] += 1; }
vertex float4 drawVertex(device const float4* v [[buffer(0)]], uint i [[vertex_id]]) { return v[i % 3]; }
fragment float4 drawColor(device const float4* c [[buffer(0)]]) { return *c; }
struct Point { float4 position [[position]]; float size [[point_size]]; };
vertex Point encodeInVertex(uint i [[vertex_id]], device Commands& icb [[buffer(0)]], device float4* v [[buffer(1)]]) {
    render_command r(icb.cmds, i);
    r.set_vertex_buffer(v, 0);
    r.draw_primitives(primitive_type::triangle, 0, 3, 1, 0);
    return {float4(-2, -2, 0, 1), 1};
}
fragment void nothing() {}
fragment void storeRange(texture2d<uint, access::write> range [[texture(0)]]) {
    range.write(0, uint2(0)); range.write(2, uint2(1, 0));
}
)";

// What the encoding shaders of this case write, for the mock's callback.
struct Model {
    uint64_t records = 0, buffer = 0, pipeline = 0;
    uint64_t bufferStep = 0;
    bool render = false, fault = false;
    unsigned encodes = 0;
    std::vector<uint32_t> groups;
    std::vector<uint64_t> bound;
};
Model model;

void complete(const detail::MockDispatch& dispatch)
{
    if (dispatch.blit)
        return;
    const auto records = std::ranges::find(dispatch.residents, model.records, &detail::MockDispatch::Resident::guest);
    if (records == dispatch.residents.end()) {
        model.groups.push_back(dispatch.groups[0]);
        return;
    }
    ++model.encodes;
    auto* header = reinterpret_cast<DirectICBHeader*>(const_cast<std::byte*>(records->bytes.data()));
    auto* record = reinterpret_cast<DirectICBRecord*>(header + 1);
    require(records->bytes.size() >= sizeof(*header) + header->capacity * sizeof(*record), "the records range is whole");
    if (model.fault) {
        header->fault = 1;
        return;
    }
    for (uint32_t i = 0; i < header->capacity; ++i) {
        auto& r = record[i];
        r = {};
        r.pipeline = model.pipeline;
        const DirectICBRecord::Buffer buffer{model.buffer + model.bufferStep * i, UINT64_MAX};
        r.action = model.render ? DirectICBAction::draw : DirectICBAction::groups;
        if (model.render) {
            r.buffers[1][0] = buffer;
            r.buffers[2][0] = {model.buffer, 0};
            const uint32_t draw[] = {MTLPrimitiveTypeTriangle, 0, 3 * (i + 1), 1, 0};
            std::ranges::copy(draw, r.arguments);
        } else {
            r.buffers[0][0] = buffer;
            const uint32_t grid[] = {i + 2, 1, 1, 1, 1, 1};
            std::ranges::copy(grid, r.arguments);
        }
    }
}

std::vector<uint32_t> drawnVertices()
{
    const auto draws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
    std::vector<DirectHostKernelDraw> found(64);
    found.resize(std::min(draws(found.data(), found.size()), found.size()));
    std::vector<uint32_t> vertices;
    for (const auto& draw : found)
        vertices.push_back(draw.vertices);
    return vertices;
}

} // namespace dm197Fixture

static void dm197(id<MTLDevice> device, char**)
{
    using namespace dm197Fixture;
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@(source) options:nil error:&error];
    require(library, error.localizedDescription.UTF8String ?: "dm197 shaders");
    const auto kernel = [&](NSString* name, bool indirect) {
        auto* desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = [library newFunctionWithName:name];
        desc.supportIndirectCommandBuffers = indirect;
        auto state = [device newComputePipelineStateWithDescriptor:desc options:0 reflection:nil error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm197 compute pipeline");
        return state;
    };
    const auto render = [&](NSString* vertex, NSString* fragment, bool indirect) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:vertex];
        desc.fragmentFunction = [library newFunctionWithName:fragment];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.supportIndirectCommandBuffers = indirect;
        auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm197 render pipeline");
        require(state.supportIndirectCommandBuffers == indirect, "a render pipeline answers its descriptor's flag");
        return state;
    };
    auto drawState = render(@"drawVertex", @"drawColor", true);
    auto queue = [device newCommandQueue];
    auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
    spec.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:spec];
    const auto pass = [&](MTLStorageMode depth = MTLStorageModeShared) {
        auto* desc = [MTLRenderPassDescriptor renderPassDescriptor];
        desc.colorAttachments[0].texture = target;
        desc.colorAttachments[0].loadAction = MTLLoadActionClear;
        desc.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (depth == MTLStorageModeMemoryless) {
            auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget;
            d.storageMode = depth;
            desc.depthAttachment.texture = [device newTextureWithDescriptor:d];
            desc.depthAttachment.loadAction = MTLLoadActionClear;
            desc.depthAttachment.storeAction = MTLStoreActionDontCare;
        }
        return desc;
    };
    auto data = [device newBufferWithLength:4096 options:shared];
    const auto commandsOf = [&](bool draws, bool inherit, NSUInteger count) {
        auto* desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = draws ? MTLIndirectCommandTypeDraw : MTLIndirectCommandTypeConcurrentDispatch;
        desc.inheritPipelineState = inherit;
        desc.inheritBuffers = NO;
        desc.maxVertexBufferBindCount = desc.maxFragmentBufferBindCount = draws ? 1 : 0;
        desc.maxKernelBufferBindCount = draws ? 0 : 1;
        auto icb = [device newIndirectCommandBufferWithDescriptor:desc maxCommandCount:count options:MTLResourceStorageModePrivate];
        require(icb && icb.gpuResourceID._impl && icb.gpuResourceID._impl < UINT32_MAX / 2, "a small resource ID, as Metal's");
        return icb;
    };
    const auto argumentsOf = [&](id<MTLFunction> function, id<MTLIndirectCommandBuffer> icb, id state) {
        auto encoder = [function newArgumentEncoderWithBufferIndex:0];
        auto arguments = [device newBufferWithLength:encoder.encodedLength options:shared];
        [encoder setArgumentBuffer:arguments offset:0];
        [encoder setIndirectCommandBuffer:icb atIndex:0];
        if ([state conformsToProtocol:@protocol(MTLRenderPipelineState)])
            [encoder setRenderPipelineState:state atIndex:1];
        else
            [encoder setComputePipelineState:state atIndex:1];
        return arguments;
    };
    const auto encode = [&](id<MTLCommandBuffer> commands, id<MTLComputePipelineState> state, id<MTLBuffer> arguments,
                            id<MTLIndirectCommandBuffer> icb) {
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:state];
        [encoder setBuffer:arguments offset:0 atIndex:0];
        [encoder setBuffer:data offset:0 atIndex:1];
        [encoder useResource:icb usage:MTLResourceUsageWrite];
        [encoder dispatchThreads:MTLSizeMake(icb.size, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    };
    const auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    const auto record = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
    callback(complete);

    auto encodeDraws = kernel(@"encodeDraws", false), encodeDispatches = kernel(@"encodeDispatches", false);
    auto leaf = kernel(@"leaf", true);

    // Draws a kernel encodes, each with its pipeline and its buffer, between two draws of the encoder's own.
    {
        auto icb = commandsOf(true, false, 4);
        auto arguments = argumentsOf([library newFunctionWithName:@"encodeDraws"], icb, drawState);
        uint64_t words[2];
        std::memcpy(words, arguments.contents, sizeof(words));
        require(words[0] == icb.gpuResourceID._impl && words[1] == drawState.gpuResourceID._impl, "argument words");
        model = {.records = directICBRecordsAddress(words[0]), .buffer = data.gpuAddress, .pipeline = words[1],
                 .bufferStep = 48, .render = true};
        for (const bool residentHeap : {false, true}) {
            id<MTLBuffer> vertices = data;
            id<MTLHeap> heap = nil;
            if (residentHeap) {
                auto* heapSpec = [MTLHeapDescriptor new];
                heapSpec.size = 65536;
                heapSpec.storageMode = MTLStorageModeShared;
                heap = [device newHeapWithDescriptor:heapSpec];
                vertices = [heap newBufferWithLength:4096 options:shared];
                model.buffer = vertices.gpuAddress;
            }
            record(true);
            auto commands = [queue commandBuffer];
            encode(commands, encodeDraws, arguments, icb);
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass()];
            [encoder setRenderPipelineState:drawState];
            [encoder setVertexBuffer:data offset:0 atIndex:0];
            [encoder setFragmentBuffer:data offset:0 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:30];
            if (heap)
                [encoder useHeap:heap];
            else
                [encoder useResource:vertices usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
            const auto range = MTLIndirectCommandBufferExecutionRangeMake(1, 3);
            auto ranges = [device newBufferWithBytes:&range length:sizeof(range) options:shared];
            [encoder executeCommandsInBuffer:icb indirectBuffer:ranges indirectBufferOffset:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:33];
            [encoder endEncoding];
            finish(commands);
            require(drawnVertices() == std::vector<uint32_t>{30, 6, 9, 12, 33}, "the kernel's draws run in their place");
            record(false);
        }
        require(model.encodes == 2, "the kernel found the records at their address");
    }

    // Dispatches a kernel encodes.
    {
        auto icb = commandsOf(false, false, 3);
        auto arguments = argumentsOf([library newFunctionWithName:@"encodeDispatches"], icb, leaf);
        model = {.records = directICBRecordsAddress(icb.gpuResourceID._impl), .buffer = data.gpuAddress,
                 .pipeline = leaf.gpuResourceID._impl, .bufferStep = 16};
        auto commands = [queue commandBuffer];
        encode(commands, encodeDispatches, arguments, icb);
        auto encoder = [commands computeCommandEncoder];
        [encoder useResource:data usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 3)];
        [encoder endEncoding];
        finish(commands);
        require(model.groups == std::vector<uint32_t>{2, 3, 4}, "the kernel's dispatches run");

        // A command the descriptor does not allow, and one that names no resident buffer, fail their command buffer
        // alone.
        for (const bool fault : {true, false}) {
            model.fault = fault;
            model.buffer = fault ? data.gpuAddress : UINT64_C(0x7000000000);
            auto failing = [queue commandBuffer];
            encode(failing, encodeDispatches, arguments, icb);
            encoder = [failing computeCommandEncoder];
            [encoder useResource:data usage:MTLResourceUsageRead | MTLResourceUsageWrite];
            [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 3)];
            [encoder endEncoding];
            [failing commit];
            [failing waitUntilCompleted];
            require(failing.status == MTLCommandBufferStatusError &&
                    [failing.error.localizedDescription containsString:fault ? @"descriptor does not allow" : @"not resident"],
                    "an invalid encoded command is reported");
        }
        model.buffer = data.gpuAddress;
        model.groups.clear();
        commands = [queue commandBuffer];
        encode(commands, encodeDispatches, arguments, icb);
        encoder = [commands computeCommandEncoder];
        [encoder useResource:data usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 3)];
        [encoder endEncoding];
        finish(commands);
        require(model.groups == std::vector<uint32_t>{2, 3, 4}, "the next command buffer is whole");
    }

    // Commands a vertex function encodes for its own pass (WebKit's render bundles): the pass ends at the execute call
    // so that the CPU can read them, and goes on with its attachments' contents, a memoryless depth included.
    {
        auto icb = commandsOf(true, true, 2);
        for (NSUInteger i = 0; i < 2; ++i) {
            auto command = [icb indirectRenderCommandAtIndex:i];
            [command setVertexBuffer:data offset:0 atIndex:0];
            [command setFragmentBuffer:data offset:0 atIndex:0];
            [command drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 * (i + 1) instanceCount:1 baseInstance:0];
        }
        auto* encodeSpec = [MTLRenderPipelineDescriptor new];
        encodeSpec.vertexFunction = [library newFunctionWithName:@"encodeInVertex"];
        encodeSpec.fragmentFunction = [library newFunctionWithName:@"nothing"];
        encodeSpec.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        encodeSpec.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        auto encodeState = [device newRenderPipelineStateWithDescriptor:encodeSpec error:&error];
        require(encodeState, error.localizedDescription.UTF8String ?: "dm197 encoding vertex pipeline");
        encodeSpec.vertexFunction = [library newFunctionWithName:@"drawVertex"];
        encodeSpec.fragmentFunction = [library newFunctionWithName:@"drawColor"];
        encodeSpec.supportIndirectCommandBuffers = YES;
        auto inherited = [device newRenderPipelineStateWithDescriptor:encodeSpec error:&error];
        require(inherited, error.localizedDescription.UTF8String ?: "dm197 inherited pipeline");
        auto arguments = argumentsOf([library newFunctionWithName:@"encodeInVertex"], icb, drawState);
        for (const bool encodes : {true, false}) {
            const auto before = readStats();
            record(true);
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass(MTLStorageModeMemoryless)];
            if (encodes) {
                [encoder useResource:icb usage:MTLResourceUsageWrite stages:MTLRenderStageVertex];
                [encoder setRenderPipelineState:encodeState];
                [encoder setVertexBuffer:arguments offset:0 atIndex:0];
                [encoder setVertexBuffer:data offset:0 atIndex:1];
                [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:2];
                [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageVertex
                                   beforeStages:MTLRenderStageVertex];
            }
            [encoder setRenderPipelineState:inherited];
            [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(0, 2)];
            [encoder endEncoding];
            finish(commands);
            const auto after = readStats();
            const auto vertices = drawnVertices();
            record(false);
            require(after.renders == before.renders + (encodes ? 2 : 1), "only a pass that writes the commands is split");
            require(vertices == (encodes ? std::vector<uint32_t>{2, 3, 6} : std::vector<uint32_t>{3, 6}),
                    "every draw of the split pass runs once");
        }

        // A draw of the pass stores the range of commands through a texture over its buffer.
        encodeSpec.fragmentFunction = [library newFunctionWithName:@"storeRange"];
        auto storeState = [device newRenderPipelineStateWithDescriptor:encodeSpec error:&error];
        require(storeState, error.localizedDescription.UTF8String ?: "dm203 range pipeline");
        const MTLIndirectCommandBufferExecutionRange both{0, 2};
        auto ranges = [device newBufferWithLength:256 options:shared];
        std::memcpy(ranges.contents, &both, sizeof(both));
        auto* texels = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:2 height:1 mipmapped:NO];
        texels.storageMode = MTLStorageModeShared;
        texels.usage = MTLTextureUsageShaderWrite;
        auto rangeTexture = [ranges newTextureWithDescriptor:texels offset:0 bytesPerRow:256];
        require(rangeTexture, "dm203 texture over the range");
        for (const bool stores : {true, false}) {
            const auto before = readStats();
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass(MTLStorageModeMemoryless)];
            [encoder setRenderPipelineState:stores ? storeState : inherited];
            [encoder setVertexBuffer:data offset:0 atIndex:0];
            [encoder setFragmentBuffer:data offset:0 atIndex:0];
            [encoder setFragmentTexture:rangeTexture atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder setRenderPipelineState:inherited];
            [encoder executeCommandsInBuffer:icb indirectBuffer:ranges indirectBufferOffset:0];
            [encoder endEncoding];
            finish(commands);
            require(readStats().renders == before.renders + (stores ? 2 : 1), "only a pass that writes the range is split");
        }
    }
    callback(nullptr);
    std::puts("dm-197: draws and dispatches encoded by kernels and vertex functions run");
}
