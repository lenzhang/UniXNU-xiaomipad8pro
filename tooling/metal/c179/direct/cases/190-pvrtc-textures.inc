/* SPDX-License-Identifier: MIT */
// dm-190: PVRTC (MTL 160-167, Apple1). The texture keeps its blocks; an encoder that samples it decodes them into the
// companion first (pvrtc_decode_fs, compared with Apple's GPU in kernels/video_codec_tests.mm). Metal's rules, measured
// on Apple's device (M5 Pro): the CPU's data is in Morton order whatever the pitch, a blit's is in rows, small levels
// hold as many blocks as they cover, sizes are square powers of two, a view may only change the transfer function.

static void dm190(id<MTLDevice> device, char** argv)
{
    using namespace dm188Fixture;
    require([[(id)device valueForKey:@"supportsPVRTC"] boolValue], "dm190 device answer");
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    auto* pipelineDesc = [MTLRenderPipelineDescriptor new];
    pipelineDesc.vertexFunction = [shaders newFunctionWithName:@"xr_vs"];
    pipelineDesc.fragmentFunction = [shaders newFunctionWithName:@"xr_fs"];
    pipelineDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError* error = nil;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:pipelineDesc error:&error];
    require(pipeline, error.localizedDescription.UTF8String ?: "dm190 pipeline");
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto target = [device newTextureWithDescriptor:describe(MTLPixelFormatBGRA8Unorm, 32, 32)];
    const auto describePvrtc = [](NSUInteger format, NSUInteger width, NSUInteger height) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(format) width:width height:height mipmapped:YES];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        return desc;
    };
    const auto sampling = [&](id<MTLTexture> source, unsigned times) {
        return run(queue, ^(id<MTLCommandBuffer> commands) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:pipeline];
            [encoder setFragmentSamplerState:sampler atIndex:1];
            for (unsigned i = 0; i < times; ++i) {
                [encoder setFragmentTexture:source atIndex:3];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [encoder endEncoding];
        });
    };

    for (NSUInteger format = 160; format < 168; ++format) {
        const NSUInteger blockWidth = format & 2 ? 4 : 8;
        auto* desc = describePvrtc(format, 64, 64);
        auto texture = [device newTextureWithDescriptor:desc];
        auto copy = [device newTextureWithDescriptor:desc];
        require(texture && copy && texture.pixelFormat == format && texture.mipmapLevelCount == 7, "dm190 PVRTC texture");
        for (NSUInteger level = 0; level < 7; ++level) {
            const NSUInteger size = 64 >> level, width = std::max<NSUInteger>(1, size / blockWidth), height = std::max<NSUInteger>(1, size / 4);
            std::vector<uint64_t> file(width * height), back(file.size());
            for (size_t i = 0; i < file.size(); ++i)
                file[i] = (i + 1) * 0x0101010101010101u + level;
            const auto region = MTLRegionMake2D(0, 0, size, size);
            [texture replaceRegion:region mipmapLevel:level withBytes:file.data() bytesPerRow:0];
            [texture getBytes:back.data() bytesPerRow:0 fromRegion:region mipmapLevel:level];
            require(back == file, "dm190 CPU round trip");
            auto rows = [device newBufferWithLength:file.size() * 8 options:shared];
            auto commands = [queue commandBuffer];
            auto blit = [commands blitCommandEncoder];
            [blit copyFromTexture:texture sourceSlice:0 sourceLevel:level sourceOrigin:region.origin sourceSize:region.size toBuffer:rows
                destinationOffset:0 destinationBytesPerRow:width * 8 destinationBytesPerImage:file.size() * 8
                          options:MTLBlitOptionRowLinearPVRTC];
            [blit copyFromBuffer:rows sourceOffset:0 sourceBytesPerRow:width * 8 sourceBytesPerImage:file.size() * 8 sourceSize:region.size
                       toTexture:copy destinationSlice:0 destinationLevel:level destinationOrigin:region.origin
                         options:MTLBlitOptionRowLinearPVRTC];
            [blit endEncoding];
            finish(commands);
            const auto* row = static_cast<const uint64_t*>(rows.contents);
            require(height < 2 || (row[width] == file[1] && (width < 2 || (row[1] == file[2] && row[width + 1] == file[3]))),
                    "dm190 a blit's blocks are in rows");
            [copy getBytes:back.data() bytesPerRow:0 fromRegion:region mipmapLevel:level];
            require(back == file, "dm190 blit round trip");
        }
        // Seven levels decoded once for an encoder, then the draws.
        auto draws = sampling(texture, 2);
        expect(draws.size() == 9 && draws[7].sampled[0] == draws[0].target && draws[8].sampled[0] == draws[0].target,
               "dm190 decode before the draws", draws);
        auto view = [texture newTextureViewWithPixelFormat:MTLPixelFormat(format ^ 1) textureType:MTLTextureType2D
                                                   levels:NSMakeRange(1, 2) slices:NSMakeRange(0, 1)];
        require(view && view.width == 32, "dm190 transfer-function view");
        const auto blocks = draws[1].sampled[0];
        draws = sampling(view, 1);
        expect(draws.size() == 3 && draws[0].sampled[0] == blocks, "dm190 a view decodes its own levels", draws);
    }
    auto* layers = describePvrtc(162, 16, 16);
    layers.textureType = MTLTextureTypeCube;
    require([device newTextureWithDescriptor:layers], "dm190 PVRTC cube");
    layers.textureType = MTLTextureType2DArray;
    layers.arrayLength = 3;
    auto array = [device newTextureWithDescriptor:layers];
    require(array, "dm190 PVRTC array");
    require(![device newTextureWithDescriptor:describePvrtc(162, 32, 16)] && ![device newTextureWithDescriptor:describePvrtc(166, 24, 24)],
            "dm190 PVRTC sizes are square powers of two");
    auto* volume = describePvrtc(162, 16, 16);
    volume.textureType = MTLTextureType3D;
    volume.depth = 4;
    require(![device newTextureWithDescriptor:volume], "dm190 no PVRTC volume");
    auto* attachment = describePvrtc(162, 16, 16);
    attachment.usage = MTLTextureUsageRenderTarget;
    require(![device newTextureWithDescriptor:attachment], "dm190 no PVRTC attachment");
    std::puts("dm-190: PVRTC textures: uploads, copies, readback, views and decoded draws for 8 formats");
}
