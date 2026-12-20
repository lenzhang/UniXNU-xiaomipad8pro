/* SPDX-License-Identifier: MIT */
// Verify a signed stage input uses its Metal format and offset, and that
// fixed and dynamically bound vertex strides reach the draw.
namespace dm115Fixture {

constexpr std::array<NSUInteger, 3> kStrides{20, 28, 36};

void check_fetches(size_t start, std::span<const NSUInteger> expected_strides)
{
    const auto records = dm05Fixture::readTrace();
    size_t draws = 0;
    for (size_t i = start; i < records.size(); ++i) {
        const auto& record = records[i];
        if (record.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        require(record.data.size() % sizeof(uint32_t) == 0, "dm115 dword IB");
        std::vector<uint32_t> words(record.data.size() / sizeof(uint32_t));
        std::memcpy(words.data(), record.data.data(), record.data.size());
        uint32_t fetch = 0, stride = 0;
        for (size_t at = 0; at < words.size();) {
            const uint32_t header = words[at++];
            const bool pkt4 = pkt_is_type4(header);
            require(pkt4 || pkt_is_type7(header), "dm115 packet header");
            const size_t count = pkt4 ? type4_pkt_size(header) : type7_pkt_size(header);
            require(count <= words.size() - at, "dm115 packet payload");
            if (pkt4) {
                const auto reg = type4_pkt_offset(header);
                const auto fetch_reg = REG_A6XX_VFD_FETCH_INSTR_INSTR(1);
                const auto stride_reg = REG_A6XX_VFD_VERTEX_BUFFER_STRIDE(1);
                if (fetch_reg >= reg && fetch_reg - reg < count)
                    fetch = words[at + fetch_reg - reg];
                if (stride_reg >= reg && stride_reg - reg < count)
                    stride = words[at + stride_reg - reg];
            } else if (cp_type7_opcode(header) == CP_DRAW_INDX_OFFSET) {
                require(pkt_field_get(A6XX_VFD_FETCH_INSTR_INSTR_IDX, fetch) == 1 &&
                        pkt_field_get(A6XX_VFD_FETCH_INSTR_INSTR_OFFSET, fetch) == 4 &&
                        pkt_field_get(A6XX_VFD_FETCH_INSTR_INSTR_FORMAT, fetch) == FMT6_32_SINT &&
                        !(fetch & A6XX_VFD_FETCH_INSTR_INSTR_FLOAT),
                        "dm115 signed VFD fetch must use byte 4 of Metal buffer 1");
                require(draws < expected_strides.size() && stride == expected_strides[draws],
                        "dm115 missing per-draw VFD stride");
                ++draws;
            }
            at += count;
        }
    }
    require(draws == expected_strides.size(), "dm115 missing signed vertex draws");
}

} // namespace dm115Fixture

static void dm115(id<MTLDevice> device, char** argv)
{
    using namespace dm115Fixture;

    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    require(shaders && queue, "dm115 library and queue");
    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                         width:64 height:64 mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:descriptor];
    require(target != nil, "dm115 target texture");

    // Use separate streams here. The camera replay also covers an interleaved layout.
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
        require(state && !error, error.localizedDescription.UTF8String ?: "dm115 pipeline with a signed attribute");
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
        check_fetches(t0, std::span(kStrides).subspan(k, 1));
    }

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
    constexpr std::array<NSUInteger, 4> dynamic_strides{20, 28, 36, 32};
    check_fetches(start, dynamic_strides);
    printf("dm-115: static and dynamic strides reach the signed vertex fetch\n");
}
