/* SPDX-License-Identifier: MIT */
// dm-116: reflect and draw vertex-pulling uniform and smooth polyline
// fixtures, plus a stage-in pipeline, with unused layout metadata.

static void dm116(id<MTLDevice> device, char** argv)
{
    // The refusal counter is exported by the bundle with C++ linkage.
    NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    std::unique_ptr<void, decltype(&dlclose)> plugin(
        dlopen(executable.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL), dlclose);
    require(plugin != nullptr, "dm116 find the loaded pure Direct bundle");
    const auto failures = reinterpret_cast<uint64_t (*)()>(
        dlsym(plugin.get(), "_ZN5piano6direct19total_failure_countEv"));
    require(failures != nullptr, "dm116 find the Direct refusal counter");

    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    require(shaders && queue, "dm116 library and queue");
    require([shaders newFunctionWithName:@"mesh_vs"] && [shaders newFunctionWithName:@"flat_fs"],
            "dm116 needs the harness mesh_vs and flat_fs fixtures");

    // mesh_vs reads attribute 0 (float4) and attribute 3 (float2 at 16) of buffer 0.
    const auto makePipeline = [&](NSUInteger strayStride, bool withReflection) {
        auto* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [shaders newFunctionWithName:@"mesh_vs"];
        descriptor.fragmentFunction = [shaders newFunctionWithName:@"flat_fs"];
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        descriptor.rasterSampleCount = 1;
        auto* vertex = descriptor.vertexDescriptor;
        vertex.attributes[0].format = MTLVertexFormatFloat4;
        vertex.attributes[3].format = MTLVertexFormatFloat2;
        vertex.attributes[3].offset = 16;
        vertex.layouts[0].stride = sizeof(Vertex);
        // A stride an app left on a buffer no attribute names.
        vertex.layouts[1].stride = strayStride;
        NSError* error = nil;
        MTLRenderPipelineReflection* reflection = nil;
        auto state = withReflection
            ? [device newRenderPipelineStateWithDescriptor:descriptor options:MTLPipelineOptionBufferTypeInfo
                                                 reflection:&reflection error:&error]
            : [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        return std::pair{state, reflection};
    };

    const auto before = failures();
    auto [pipeline, reflection] = makePipeline(16, true);
    require(pipeline && reflection, "dm116 a layout no attribute names must not refuse the pipeline");
    require(reflection.vertexArguments.count == 1 && reflection.fragmentArguments.count == 0 &&
                [reflection.vertexArguments[0].name isEqualToString:@"vertexBuffer.0"] &&
                reflection.vertexArguments[0].index == 0 && reflection.vertexArguments[0].isActive,
            "dm116 reflection lists the descriptor's buffer 0 and nothing else");

    // The same descriptor without reflection asked for.
    auto [plain, none] = makePipeline(32, false);
    require(plain && !none, "dm116 the same pipeline without reflection");

    // The pipeline draws, and nothing of it was a refusal.
    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                         width:64 height:64 mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:descriptor];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    require(target && vertex, "dm116 draw fixture");
    @autoreleasepool {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto cb = [queue commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
    }
    require(failures() == before, "dm116 a created pipeline is no refusal");

    const std::array<float, 18> positions{-0.8f, -0.2f, 0, -0.8f, 0.2f, 0, 0.8f, -0.2f, 0,
                                          0.8f, -0.2f, 0, -0.8f, 0.2f, 0, 0.8f, 0.2f, 0};
    const std::array<float, 8> uniforms{1, 1, 1, 1, 64, 64, 2, 0};
    const std::array<float, 24> colors{1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 1, 1,
                                       0, 0, 1, 1, 0, 1, 0, 1, 1, 1, 0, 1};
    auto positionBuffer = [device newBufferWithBytes:positions.data() length:sizeof(positions) options:shared];
    auto uniformBuffer = [device newBufferWithBytes:uniforms.data() length:sizeof(uniforms) options:shared];
    auto colorBuffer = [device newBufferWithBytes:colors.data() length:sizeof(colors) options:shared];
    require(positionBuffer && uniformBuffer && colorBuffer, "dm116 polyline buffers");
    for (const bool smooth : {false, true}) {
        @autoreleasepool {
            auto* polyline = [MTLRenderPipelineDescriptor new];
            polyline.label = smooth ? @"polyline_smooth_fixture" : @"polyline_uniform_fixture";
            polyline.vertexFunction = [shaders newFunctionWithName:smooth ? @"polyline_smooth_vs" : @"polyline_uniform_vs"];
            polyline.fragmentFunction = [shaders newFunctionWithName:@"polyline_color_fs"];
            polyline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            polyline.vertexDescriptor.layouts[0].stride = 16;
            NSError* error = nil;
            MTLRenderPipelineReflection* bindings = nil;
            auto state = [device newRenderPipelineStateWithDescriptor:polyline
                                                               options:MTLPipelineOptionBufferTypeInfo
                                                            reflection:&bindings error:&error];
            require(state && !error, error.localizedDescription.UTF8String ?: "dm116 polyline pipeline creation");
            require(bindings.vertexArguments.count == (smooth ? 3u : 2u) &&
                    bindings.fragmentArguments.count == 0, "dm116 polyline binding count");
            unsigned slots = 0;
            for (MTLArgument* argument in bindings.vertexArguments) {
                require(argument.type == MTLArgumentTypeBuffer && argument.index >= 1 &&
                        argument.index <= (smooth ? 3u : 2u) && argument.isActive, "dm116 polyline buffer slot");
                slots |= 1u << argument.index;
            }
            require(slots == (smooth ? 0b1110u : 0b0110u), "dm116 polyline argument slots");

            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto cb = [queue commandBuffer];
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:state];
            [enc setVertexBuffer:positionBuffer offset:0 atIndex:1];
            [enc setVertexBuffer:uniformBuffer offset:0 atIndex:2];
            if (smooth)
                [enc setVertexBuffer:colorBuffer offset:0 atIndex:3];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            finish(cb);
        }
    }
    require(failures() == before, "dm116 polyline pipelines and draws do not record refusals");
    printf("dm-116: uniform and smooth vertex-pulling pipelines reflect and draw with unused layouts\n");
}
