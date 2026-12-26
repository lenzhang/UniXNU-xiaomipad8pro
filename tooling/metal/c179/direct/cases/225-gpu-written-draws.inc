/* SPDX-License-Identifier: MIT */
// dm-225: draws a shader wrote, between copies and resets of the same memory in one command buffer. The mock's callback
// writes what the encoding kernel writes (dm-203). Commands a kernel encoded are copied, their source reset and encoded
// again: each execution runs what was there at its place in the command buffer. Indirect draw arguments written, drawn,
// cleared and drawn again keep that order, at the last record a buffer holds and not past it. Commands with indices
// past their buffer, or at an address of nothing, fail their command buffer before any draw. Indexed patches at the last patch
// and control point index of their buffers, and past them, in both windings.
// dm-114, dm-195 and dm-203 have the parts alone; this case passes with and without Metal 4.

namespace dm225Fixture {

struct Model {
    uint64_t records = 0, vertices = 0, pipeline = 0, indexes = 0;
    uint32_t base = 0;                   // command i draws base + 3 * i vertices
    uint32_t indexCount = 0;
    unsigned encodes = 0;
} model;

void complete(const detail::MockDispatch& dispatch)
{
    if (dispatch.blit)
        return;
    const auto records = std::ranges::find(dispatch.residents, model.records, &detail::MockDispatch::Resident::guest);
    if (records == dispatch.residents.end())
        return;
    auto* header = reinterpret_cast<DirectICBHeader*>(const_cast<std::byte*>(records->bytes.data()));
    auto* record = reinterpret_cast<DirectICBRecord*>(header + 1);
    // The second encoding of a command buffer writes other counts.
    const uint32_t base = model.base + 30 * model.encodes++;
    for (uint32_t i = 0; i < header->capacity; ++i) {
        auto& r = record[i];
        r = {};
        r.pipeline = model.pipeline;
        r.buffers[1][0] = r.buffers[2][0] = {model.vertices, UINT64_MAX};
        if (model.indexes) {
            r.action = DirectICBAction::draw_indexed;
            const uint32_t draw[] = {MTLPrimitiveTypeTriangle, model.indexCount, MTLIndexTypeUInt16, 1, uint32_t(model.indexes),
                                     uint32_t(model.indexes >> 32), 0, 0};
            std::ranges::copy(draw, r.arguments);
        } else {
            r.action = DirectICBAction::draw;
            const uint32_t draw[] = {MTLPrimitiveTypeTriangle, 0, base + 3 * i, 1, 0};
            std::ranges::copy(draw, r.arguments);
        }
    }
}

} // namespace dm225Fixture

static void dm225(id<MTLDevice> device, char** argv)
{
    using namespace dm225Fixture;
    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:@(dm203Fixture::source) options:nil error:&error];
    require(shaders != nil, error.localizedDescription.UTF8String ?: "dm225 shaders");
    auto queue = [device newCommandQueue];
    auto* spec = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    spec.usage = MTLTextureUsageRenderTarget;
    spec.storageMode = MTLStorageModePrivate;
    auto target = [device newTextureWithDescriptor:spec];
    const auto passDescriptor = [&] {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        return pass;
    };
    const auto record = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
    symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion")(complete);

    // --- Commands encoded by a kernel.
    auto* drawing = [MTLRenderPipelineDescriptor new];
    drawing.vertexFunction = [shaders newFunctionWithName:@"drawVertex"];
    drawing.fragmentFunction = [shaders newFunctionWithName:@"drawColor"];
    drawing.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    drawing.supportIndirectCommandBuffers = YES;
    auto drawState = [device newRenderPipelineStateWithDescriptor:drawing error:&error];
    auto encodeFunction = [shaders newFunctionWithName:@"encodeDraws"];
    auto encodeState = [device newComputePipelineStateWithFunction:encodeFunction error:&error];
    require(drawState && encodeState, error.localizedDescription.UTF8String ?: "dm225 pipelines");
    auto data = [device newBufferWithLength:4096 options:shared];
    const auto commandsOf = [&] {
        auto* d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
        d.inheritPipelineState = NO;
        d.inheritBuffers = NO;
        d.maxVertexBufferBindCount = d.maxFragmentBufferBindCount = 1;
        return [device newIndirectCommandBufferWithDescriptor:d maxCommandCount:4 options:MTLResourceStorageModePrivate];
    };
    auto from = commandsOf(), to = commandsOf();
    auto argumentEncoder = [encodeFunction newArgumentEncoderWithBufferIndex:0];
    auto arguments = [device newBufferWithLength:argumentEncoder.encodedLength options:shared];
    [argumentEncoder setArgumentBuffer:arguments offset:0];
    [argumentEncoder setIndirectCommandBuffer:from atIndex:0];
    [argumentEncoder setRenderPipelineState:drawState atIndex:1];
    const auto encode = [&](id<MTLCommandBuffer> commands) {
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:encodeState];
        [encoder setBuffer:arguments offset:0 atIndex:0];
        [encoder setBuffer:data offset:0 atIndex:1];
        [encoder useResource:from usage:MTLResourceUsageWrite];
        [encoder dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    };
    const auto execute = [&](id<MTLCommandBuffer> commands, id<MTLIndirectCommandBuffer> which, NSRange range, id<MTLBuffer> resident) {
        auto encoder = [commands renderCommandEncoderWithDescriptor:passDescriptor()];
        [encoder useResource:resident usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [encoder executeCommandsInBuffer:which withRange:range];
        [encoder endEncoding];
    };
    model = {.records = directICBRecordsAddress(from.gpuResourceID._impl), .vertices = data.gpuAddress,
             .pipeline = drawState.gpuResourceID._impl, .base = 3};
    record(true);
    auto commands = [queue commandBuffer];
    encode(commands);                                             // from: 3 6 9 12
    execute(commands, from, NSMakeRange(0, 1), data);             // 3
    auto blit = [commands blitCommandEncoder];
    [blit copyIndirectCommandBuffer:from sourceRange:NSMakeRange(1, 3) destination:to destinationIndex:0];   // to: 6 9 12
    [blit resetCommandsInBuffer:from withRange:NSMakeRange(0, 4)];
    [blit resetCommandsInBuffer:to withRange:NSMakeRange(1, 1)];                                            // to: 6 - 12
    [blit endEncoding];
    execute(commands, from, NSMakeRange(0, 4), data);             // nothing
    execute(commands, to, NSMakeRange(0, 4), data);               // 6 12
    encode(commands);                                             // from: 33 36 39 42
    execute(commands, to, NSMakeRange(0, 4), data);               // 6 12: a copy, not a view
    execute(commands, from, NSMakeRange(2, 2), data);             // 39 42
    finish(commands);
    const auto drawn = dm203Fixture::drawnVertices();
    record(false);
    require(model.encodes == 2 && drawn == std::vector<uint32_t>{3, 6, 12, 6, 12, 39, 42},
            "dm225 each execution runs the commands of its place in the command buffer");

    // Indexed commands: the last index of the buffer, one more, and an address of nothing.
    const std::array<uint16_t, 6> words{0, 1, 2, 2, 1, 0};
    auto indexes = [device newBufferWithBytes:words.data() length:sizeof(words) options:shared];
    struct Row { uint64_t address; uint32_t count; bool runs; };
    for (const Row row : {Row{indexes.gpuAddress + 6, 3, true}, Row{indexes.gpuAddress + 6, 6, false},
                          Row{indexes.gpuAddress, UINT32_MAX - 2, false}, Row{UINT64_C(0x7000000000), 3, false}}) {
        model.indexes = row.address;
        model.indexCount = row.count;
        record(true);
        const size_t start = dm05Fixture::readTrace().size();
        commands = [queue commandBuffer];
        encode(commands);
        auto encoder = [commands renderCommandEncoderWithDescriptor:passDescriptor()];
        for (id<MTLBuffer> buffer : {data, indexes})
            [encoder useResource:buffer usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [encoder executeCommandsInBuffer:from withRange:NSMakeRange(0, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        const auto counts = dm203Fixture::drawnVertices();
        record(false);
        const bool ran = commands.status == MTLCommandBufferStatusCompleted;
        // Either answer is safe for a range past the buffer: an error, or a draw that reads no index past it.
        if (row.runs ? !ran || counts != std::vector<uint32_t>{3} : ran && !counts.empty()) {
            std::string seen;
            for (const auto& draw : dm195Fixture::draws(start))
                seen += " count " + std::to_string(draw.count);
            throw std::runtime_error("dm225 an indexed command of " + std::to_string(row.count) + " indices" + seen + " " +
                                     (commands.error.localizedDescription.UTF8String ?: "completed"));
        }
    }
    model.indexes = 0;

    // --- Indirect draw arguments a kernel wrote, drawn, cleared by a blit and drawn again.
    auto generic = library(device, argv[4]);
    auto writer = [device newComputePipelineStateWithFunction:[generic newFunctionWithName:@"generic_private"] error:&error];
    auto tests = library(device, argv[2]);
    auto flat = renderPipeline(device, tests, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    constexpr NSUInteger size = 16 + sizeof(MTLDrawPrimitivesIndirectArguments);
    auto written = [device newBufferWithLength:size options:MTLResourceStorageModePrivate];
    const auto drawAt = [&](id<MTLCommandBuffer> into, NSUInteger offset) {
        auto encoder = [into renderCommandEncoderWithDescriptor:passDescriptor()];
        [encoder setRenderPipelineState:flat];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:written indirectBufferOffset:offset];
        [encoder endEncoding];
    };
    const auto before = readStats();
    const size_t start = dm05Fixture::readTrace().size();
    commands = [queue commandBuffer];
    auto compute = [commands computeCommandEncoder];
    [compute setComputePipelineState:writer];
    [compute setBuffer:written offset:0 atIndex:0];
    [compute dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [compute endEncoding];
    drawAt(commands, 16);
    blit = [commands blitCommandEncoder];
    [blit fillBuffer:written range:NSMakeRange(0, size) value:0];
    [blit endEncoding];
    drawAt(commands, 16);
    finish(commands);
    const auto after = readStats();
    const auto indirect = dm114Fixture::indirectPacketsSince(start);
    require(indirect.size() == 2 && indirect[0].arguments_address == written.gpuAddress + 16 &&
            indirect[1].arguments_address == written.gpuAddress + 16, "dm225 both draws read the last record");
    require(after.renders == before.renders + 2 && after.dispatches >= before.dispatches + 1,
            "dm225 the clear between two draws keeps them in two passes");
    for (const NSUInteger offset : {NSUInteger(20), NSUInteger(18), size, NSUIntegerMax - 3}) {
        const size_t from = dm05Fixture::readTrace().size();
        commands = [queue commandBuffer];
        drawAt(commands, offset);
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusError && dm114Fixture::indirectPacketsSince(from).empty(),
                "dm225 no draw reads arguments past the buffer or off their alignment");
    }

    // --- Indexed patches at the edge of their index buffers, in both windings.
    std::array<uint16_t, 64> half;
    half.fill(0x4000);
    auto factors = [device newBufferWithBytes:half.data() length:sizeof(half) options:shared];
    auto points = [device newBufferWithLength:64 * sizeof(Vertex) options:shared];
    const std::array<uint32_t, 3> patchWords{0, 2, 1};
    auto patchIndexes = [device newBufferWithBytes:patchWords.data() length:sizeof(patchWords) options:shared];
    for (const auto winding : {MTLWindingClockwise, MTLWindingCounterClockwise}) {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [tests newFunctionWithName:@"patch_triangle_vs"];
        d.fragmentFunction = [tests newFunctionWithName:@"flat_fs"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto* layout = [MTLVertexDescriptor new];
        layout.attributes[0].format = MTLVertexFormatFloat4;
        layout.attributes[3].format = MTLVertexFormatFloat2;
        layout.attributes[3].offset = 16;
        layout.attributes[1].format = MTLVertexFormatFloat2;
        layout.attributes[1].bufferIndex = 1;
        layout.layouts[0].stride = sizeof(Vertex);
        layout.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
        layout.layouts[1].stride = 8;
        layout.layouts[1].stepFunction = MTLVertexStepFunctionPerPatch;
        d.vertexDescriptor = layout;
        d.maxTessellationFactor = 16;
        d.tessellationOutputWindingOrder = winding;
        d.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
        d.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeUInt16;
        auto patchState = [device newRenderPipelineStateWithDescriptor:d error:&error];
        require(patchState != nil, error.localizedDescription.UTF8String ?: "dm225 patch pipeline");
        struct Edge { NSUInteger start, count, patchOffset, controlOffset; };
        const Edge edges[] = {{2, 1, 0, 6}, {0, 1, 8, 6}, {0, 4, 0, 0}, {0, 1, 12, 12}, {0, 1, NSUIntegerMax - 3, 0}, {0, 1, 0, NSUIntegerMax - 1}};
        const size_t begin = dm05Fixture::readTrace().size();
        size_t completed = 0;
        for (const auto& edge : edges) {
            commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:passDescriptor()];
            [encoder setRenderPipelineState:patchState];
            [encoder setVertexBuffer:points offset:0 atIndex:0];
            [encoder setVertexBuffer:points offset:0 atIndex:1];
            [encoder setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            [encoder drawIndexedPatches:3 patchStart:edge.start patchCount:edge.count patchIndexBuffer:patchIndexes
                 patchIndexBufferOffset:edge.patchOffset controlPointIndexBuffer:indexes
                 controlPointIndexBufferOffset:edge.controlOffset instanceCount:1 baseInstance:0];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            const bool ran = commands.status == MTLCommandBufferStatusCompleted;
            require(ran || &edge - edges >= 2, "dm225 a patch inside its index buffers draws");
            completed += ran;
        }
        // The hull stage has each index buffer's address and its end: an index past it is no patch.
        const auto seen = dm195Fixture::draws(begin);
        require(seen.size() == completed, "dm225 a draw for each command buffer that ran");
        require(seen[0].hull[4 * 1 + 2] >= sizeof(patchWords) && seen[0].hull[4 * 2 + 2] == sizeof(words) - 4,
                "dm225 the hull stage knows how long its index buffers are");
        for (const auto& draw : seen) {
            const auto address = [&](size_t i) { return draw.hull[4 * i] | uint64_t(draw.hull[4 * i + 1]) << 32; };
            const auto length = [&](size_t i) { return uint64_t(draw.hull[4 * i + 2]); };
            require(dm195Fixture::patches(draw) &&
                    (draw.regs.at(REG_A8XX_PC_DS_PARAM) & A8XX_PC_DS_PARAM_OUTPUT__MASK) ==
                        A8XX_PC_DS_PARAM_OUTPUT(winding == MTLWindingClockwise ? TESS_CW_TRIS : TESS_CCW_TRIS), "dm225 the winding");
            for (const auto& [slot, buffer] : {std::pair{size_t(1), patchIndexes}, std::pair{size_t(2), indexes}})
                require(!address(slot) || (address(slot) >= buffer.gpuAddress &&
                                           address(slot) + length(slot) <= buffer.gpuAddress + ((buffer.length + 3) & ~NSUInteger(3))),
                        "dm225 the hull stage's index ranges end with their buffers");
        }
    }
    symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion")(nullptr);
}
