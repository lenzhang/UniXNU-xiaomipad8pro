/* SPDX-License-Identifier: MIT */
// dm-189: block-compressed formats in a 3D texture (Metal's Apple3 ASTC and Mac2 BC volumes): slices of 2D blocks.
// Creation with a mip chain, upload by the CPU and by a blit, a volume copy, readback of every level and a draw that
// samples the volume. The layout itself is compared with Mesa's fdl6 in tex/DirectTextureTests.cpp; that the
// hardware decodes the blocks of a slice is the tablet's row cap.vol.*.

static void dm189(id<MTLDevice> device, char** argv)
{
    require([[(id)device valueForKey:@"supports3DBCTextures"] boolValue] && [[(id)device valueForKey:@"supports3DASTCTextures"] boolValue],
            "dm189 device answers");
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    auto* pipelineDesc = [MTLRenderPipelineDescriptor new];
    pipelineDesc.vertexFunction = [shaders newFunctionWithName:@"quad_vs"];
    pipelineDesc.fragmentFunction = [shaders newFunctionWithName:@"volume_fs"];
    pipelineDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto* vertex = [MTLVertexDescriptor new];
    vertex.attributes[0].format = MTLVertexFormatFloat4;
    vertex.attributes[3].format = MTLVertexFormatFloat2;
    vertex.attributes[3].offset = 16;
    vertex.layouts[0].stride = sizeof(Vertex);
    pipelineDesc.vertexDescriptor = vertex;
    NSError* error = nil;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:pipelineDesc error:&error];
    require(pipeline, error.localizedDescription.UTF8String ?: "dm189 pipeline");
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
    targetDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDesc];
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];

    struct Format { MTLPixelFormat format; NSUInteger bw, bh, bytes; };
    for (const auto& [format, bw, bh, bytes] : {Format{MTLPixelFormatBC1_RGBA, 4, 4, 8}, {MTLPixelFormatBC3_RGBA_sRGB, 4, 4, 16},
                                                {MTLPixelFormatBC7_RGBAUnorm, 4, 4, 16}, {MTLPixelFormatASTC_4x4_LDR, 4, 4, 16},
                                                {MTLPixelFormatASTC_8x8_sRGB, 8, 8, 16}, {MTLPixelFormatASTC_12x10_LDR, 12, 10, 16}}) {
        auto* desc = [MTLTextureDescriptor new];
        desc.textureType = MTLTextureType3D;
        desc.pixelFormat = format;
        desc.width = 48;
        desc.height = 40;
        desc.depth = 6;
        desc.mipmapLevelCount = 4;
        desc.usage = MTLTextureUsageShaderRead;
        auto first = [device newTextureWithDescriptor:desc];
        desc.storageMode = MTLStorageModePrivate;
        auto second = [device newTextureWithDescriptor:desc];
        require(first && second && first.depth == 6 && first.mipmapLevelCount == 4, "dm189 compressed volume creation");
        for (NSUInteger level = 0; level < 4; ++level) {
            const NSUInteger width = std::max<NSUInteger>(1, 48 >> level), height = std::max<NSUInteger>(1, 40 >> level),
                             depth = std::max<NSUInteger>(1, 6 >> level);
            const NSUInteger row = (width + bw - 1) / bw * bytes, image = row * ((height + bh - 1) / bh);
            std::vector<uint8_t> blocks(image * depth), back(blocks.size());
            for (size_t i = 0; i < blocks.size(); ++i)
                blocks[i] = uint8_t(i * 7 + i / image * 31 + level);
            const auto region = MTLRegionMake3D(0, 0, 0, width, height, depth);
            // CPU upload, volume copy, blit readback; then a blit upload of the last slice, read by the CPU.
            [first replaceRegion:region mipmapLevel:level slice:0 withBytes:blocks.data() bytesPerRow:row bytesPerImage:image];
            auto staging = [device newBufferWithLength:blocks.size() options:shared];
            auto source = [device newBufferWithBytes:blocks.data() length:image options:shared];
            auto commands = [queue commandBuffer];
            auto blit = [commands blitCommandEncoder];
            [blit copyFromTexture:first sourceSlice:0 sourceLevel:level sourceOrigin:region.origin sourceSize:region.size
                        toTexture:second destinationSlice:0 destinationLevel:level destinationOrigin:region.origin];
            [blit copyFromTexture:second sourceSlice:0 sourceLevel:level sourceOrigin:region.origin sourceSize:region.size
                         toBuffer:staging destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:image];
            [blit copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:image
                      sourceSize:MTLSizeMake(width, height, 1) toTexture:first destinationSlice:0 destinationLevel:level
               destinationOrigin:MTLOriginMake(0, 0, depth - 1)];
            [blit endEncoding];
            finish(commands);
            require(!std::memcmp(staging.contents, blocks.data(), blocks.size()), "dm189 volume copy returns every block");
            [first getBytes:back.data() bytesPerRow:row bytesPerImage:image fromRegion:region mipmapLevel:level slice:0];
            require(std::equal(blocks.begin(), blocks.begin() + ptrdiff_t(image), back.end() - ptrdiff_t(image)) &&
                    std::equal(blocks.begin(), blocks.end() - ptrdiff_t(image), back.begin()), "dm189 one-slice upload");
        }
        const auto before = readStats();
        auto commands = [queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        const std::array<float, 4> offset{};
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBytes:vertices.data() length:sizeof(vertices) atIndex:0];
        [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
        [encoder setFragmentTexture:second atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(commands);
        require(readStats().renders == before.renders + 1, "dm189 volume draw");
    }
    std::puts("dm-189: compressed volumes: creation, uploads, copies, readback and a draw for 6 formats");
}
