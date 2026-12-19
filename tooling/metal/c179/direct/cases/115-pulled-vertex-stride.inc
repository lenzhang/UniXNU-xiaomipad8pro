/* SPDX-License-Identifier: MIT */
// dm-115: an attribute the vertex function fetches itself (Blender's overlay_extra on pad1,
// Step 78: "newRenderPipeline overlay_extra: unsupported graphics push field
// VertexBufferStride(1)"). `int vclass [[attribute(1)]]`, a signed-integer format read into an
// integer input, is pulled into the shader: the translator states its element offset as the
// vertex index times a push field, the stride of the buffer's layout. Verifies that:
//   1) the vertex stage states that field for buffer 1 and nothing else is refused;
//   2) the pipeline is created with its reflection: the descriptor's two buffers, the function's;
//   3) static layouts supply that field, and each draw of a dynamic layout snapshots the stride
//      supplied by its buffer binding.
#include "gfx/DirectGraphicsCompiler.h"

namespace dm115Fixture {

constexpr std::array<NSUInteger, 3> kStrides{20, 28, 36};

struct StrideWord {
    bool found = false;
    uint32_t offset = 0, slot = 0;
};

StrideWord strideWord(const std::vector<uint8_t>& metallib)
{
    const auto translate = symbol<decltype(&gfx_translate_air)>("gfx_translate_air");
    gfx_air_options options{};
    options.samples = 1;
    options.amplification_max = 1;
    options.amplification_count = 1;
    options.color_formats[0] = MTLPixelFormatBGRA8Unorm;
    StrideWord word;
    char error[256] = "";
    const int result = translate(metallib.data(), metallib.size(), metallib.data(), metallib.size(),
                                 "pulled_vs", "flat_fs", &options,
                                 [](void* context, const gfx_air_stage* vertex, const gfx_air_stage*) -> int {
                                     auto& word = *static_cast<StrideWord*>(context);
                                     for (size_t i = 0; i < vertex->push_count; ++i) {
                                         if (vertex->push[i].kind != GFX_VERTEX_STRIDE)
                                             continue;
                                         word.found = true;
                                         word.offset = vertex->push[i].offset;
                                         word.slot = vertex->push[i].slot;
                                     }
                                     return 0;
                                 },
                                 &word, error, sizeof(error));
    require(result == 0 && word.found && word.slot == 1 && word.offset % 4 == 0,
            error[0] ? error : "dm115 the vertex stage states no stride of buffer 1");
    return word;
}

// The uploads of one draw, in trace order, that hold `value` in dword `dword`.
std::vector<size_t> uploadsHolding(const std::vector<dm05Fixture::Record>& records, size_t start,
                                   size_t dword, uint32_t value)
{
    std::vector<size_t> uploads, hits;
    for (size_t i = start; i < records.size(); ++i) {
        const auto& record = records[i];
        if (record.meta.kind != uint32_t(DMTraceKind::upload))
            continue;
        if (!(record.data.size() & 3) && record.data.size() >= 4 * (dword + 1)) {
            uint32_t at = 0;
            std::memcpy(&at, record.data.data() + 4 * dword, 4);
            if (at == value)
                hits.push_back(uploads.size());
        }
        uploads.push_back(i);
    }
    return hits;
}

} // namespace dm115Fixture

static void dm115(id<MTLDevice> device, char** argv)
{
    using namespace dm115Fixture;

    require(access(argv[2], R_OK) == 0, "dm115 needs the harness render metallib fixture");
    std::vector<uint8_t> metallib;
    {
        FILE* file = fopen(argv[2], "rb");
        require(file != nullptr, "dm115 open the render metallib");
        std::array<uint8_t, 65536> block;
        for (size_t got; (got = fread(block.data(), 1, block.size(), file)) != 0;)
            metallib.insert(metallib.end(), block.begin(), block.begin() + got);
        fclose(file);
    }
    const auto word = strideWord(metallib);
    // GFX_PUSH_START is the push block's first dword of the driver data block.
    const size_t dword = GFX_PUSH_START + word.offset / 4;

    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    require(shaders && queue, "dm115 library and queue");
    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                         width:64 height:64 mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:descriptor];
    require(target != nil, "dm115 target texture");

    // Blender's vertex descriptor for overlay_extra: pos in buffer 0, vclass in buffer 1.
    const auto makePipeline = [&](NSUInteger stride, MTLRenderPipelineReflection** reflection) {
        auto* pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = [shaders newFunctionWithName:@"pulled_vs"];
        pipeline.fragmentFunction = [shaders newFunctionWithName:@"flat_fs"];
        pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pipeline.rasterSampleCount = 1;
        auto* vertex = pipeline.vertexDescriptor;
        vertex.attributes[0].format = MTLVertexFormatFloat3;
        vertex.attributes[1].format = MTLVertexFormatInt;
        vertex.attributes[1].offset = 4;
        vertex.attributes[1].bufferIndex = 1;
        vertex.layouts[0].stride = 12;
        vertex.layouts[1].stride = stride;
        NSError* error = nil;
        MTLRenderPipelineReflection* reflected = nil;
        auto state = reflection ? [device newRenderPipelineStateWithDescriptor:pipeline
                                                                        options:MTLPipelineOptionBufferTypeInfo
                                                                     reflection:&reflected error:&error]
                                : [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
        require(state && !error, error.localizedDescription.UTF8String ?: "dm115 pipeline with a pulled attribute");
        if (reflection)
            *reflection = reflected;
        return state;
    };

    // 1-2. The pipeline exists and its reflection is Metal's shape.
    MTLRenderPipelineReflection* reflection = nil;
    auto pipeline = makePipeline(kStrides[0], &reflection);
    require(reflection != nil && reflection.vertexArguments.count == 3 &&
            reflection.fragmentArguments.count == 0,
            "dm115 reflection lists the descriptor's two buffers and the function's one");
    const auto argument = [&](NSString* name) {
        for (MTLArgument* candidate in reflection.vertexArguments)
            if ([candidate.name isEqualToString:name])
                return candidate;
        return (MTLArgument*)nil;
    };
    require(argument(@"vertexBuffer.0").index == 0 && argument(@"vertexBuffer.1").index == 1 &&
            argument(@"vertexBuffer.1").isActive && argument(@"offset").index == 2 &&
            argument(@"offset").type == MTLArgumentTypeBuffer,
            "dm115 reflection names the buffers at Metal's indices");

    // 3. Three pipelines that differ only in the stride of buffer 1.
    const std::array<float, 9> positions{0, 0, 0, 1, 0, 0, 0, 1, 0};
    auto positionBuffer = [device newBufferWithBytes:positions.data() length:sizeof(positions) options:shared];
    std::array<uint8_t, 3 * kStrides[2]> classes{};
    for (NSUInteger i = 0; i < 3; ++i) {
        const int32_t vclass = int32_t(i) + 1;
        std::memcpy(classes.data() + 4 + i * kStrides[2], &vclass, sizeof(vclass));
    }
    auto classBuffer = [device newBufferWithBytes:classes.data() length:classes.size() options:shared];
    const float tint[4] = {0, 0.25f, 0, 0};
    auto tintBuffer = [device newBufferWithBytes:tint length:sizeof(tint) options:shared];
    require(positionBuffer && classBuffer && tintBuffer, "dm115 stream buffers");

    std::array<std::vector<size_t>, 3> hits;
    for (NSUInteger k = 0; k < kStrides.size(); ++k) {
        if (k)
            pipeline = makePipeline(kStrides[k], nullptr);
        const size_t t0 = dm05Fixture::readTrace().size();
        @autoreleasepool {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto cb = [queue commandBuffer];
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:positionBuffer offset:0 atIndex:0];
            [enc setVertexBuffer:classBuffer offset:0 atIndex:1];
            [enc setVertexBuffer:tintBuffer offset:0 atIndex:2];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            finish(cb);
        }
        hits[k] = uploadsHolding(dm05Fixture::readTrace(), t0, dword, uint32_t(kStrides[k]));
        require(!hits[k].empty(), "dm115 no upload of the draw holds the layout's stride in the push block");
    }
    // The same upload of each draw (one position in each draw's upload list) holds its stride.
    bool common = false;
    for (const size_t candidate : hits[0]) {
        if (std::ranges::find(hits[1], candidate) != hits[1].end() &&
            std::ranges::find(hits[2], candidate) != hits[2].end())
            common = true;
    }
    require(common, "dm115 one upload of each draw holds 20, 28 and 36 in the stride dword");

    auto dynamic = makePipeline(MTLBufferLayoutStrideDynamic, nullptr);
    const size_t start = dm05Fixture::readTrace().size();
    @autoreleasepool {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto cb = [queue commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:dynamic];
        [enc setVertexBuffer:tintBuffer offset:0 atIndex:2];
        const id<MTLBuffer> buffers[] = {positionBuffer, classBuffer};
        const NSUInteger offsets[] = {0, 0};
        const NSUInteger strides[] = {MTLAttributeStrideStatic, 20};
        [enc setVertexBuffers:buffers offsets:offsets attributeStrides:strides withRange:NSMakeRange(0, 2)];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setVertexBufferOffset:4 attributeStride:28 atIndex:1];
        [enc setVertexBufferOffset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setVertexBuffer:classBuffer offset:0 attributeStride:36 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setVertexBytes:classes.data() length:classes.size() attributeStride:32 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
    }
    const auto records = dm05Fixture::readTrace();
    size_t nextUpload = 0;
    for (const uint32_t stride : {20, 28, 36, 32}) {
        const auto uploads = uploadsHolding(records, start, dword, stride);
        const auto drawUpload = std::ranges::lower_bound(uploads, nextUpload);
        require(drawUpload != uploads.end(), "dm115 dynamic stride did not reach its draw's push block");
        nextUpload = *drawUpload + 1;
    }
    printf("dm-115: static layout and per-draw dynamic strides reach the pulled vertex attribute\n");
}
