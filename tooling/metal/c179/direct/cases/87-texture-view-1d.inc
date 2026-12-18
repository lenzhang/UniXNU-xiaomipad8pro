/* SPDX-License-Identifier: MIT */
// dm-87: 1D and 1DArray texture views and render sampling
// (Weather 1x newTextureView type=1d format=115 parent_type=1d_array levels=0+1 slices=0+1).

namespace dm87Fixture {

void run(id<MTLDevice> device, id<MTLLibrary> graphics)
{
    // Part 1: Exact Weather reproduction — 256x1 RGBA16Float (115) 1DArray(1) -> 1D view.
    {
        auto* desc = [MTLTextureDescriptor new];
        desc.textureType = MTLTextureType1DArray;
        desc.pixelFormat = MTLPixelFormatRGBA16Float;
        desc.width = 256;
        desc.height = 1;
        desc.depth = 1;
        desc.mipmapLevelCount = 1;
        desc.arrayLength = 1;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        desc.storageMode = MTLStorageModeShared;

        id<MTLTexture> parent = [device newTextureWithDescriptor:desc];
        require(parent != nil, "dm87 Weather 1DArray parent");
        std::vector<uint16_t> seed(256 * 4);
        for (size_t i = 0; i < seed.size(); ++i)
            seed[i] = uint16_t(0x3c00u ^ ((i & 0x3fu) << 4));
        [parent replaceRegion:MTLRegionMake1D(0, 256) mipmapLevel:0 slice:0
                    withBytes:seed.data() bytesPerRow:0 bytesPerImage:0];

        id<MTLTexture> view1d = [parent newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float
                                                          textureType:MTLTextureType1D
                                                               levels:NSMakeRange(0, 1)
                                                               slices:NSMakeRange(0, 1)];
        require(view1d != nil, "dm87 Weather 1DArray -> 1D view refused");
        require(view1d.textureType == MTLTextureType1D && view1d.width == 256 &&
                view1d.height == 1 && view1d.arrayLength == 1 &&
                view1d.pixelFormat == MTLPixelFormatRGBA16Float,
                "dm87 Weather 1D view geometry");

        std::vector<uint16_t> readback(256 * 4, 0);
        [view1d getBytes:readback.data() bytesPerRow:0 bytesPerImage:0
              fromRegion:MTLRegionMake1D(0, 256) mipmapLevel:0 slice:0];
        require(readback == seed, "dm87 Weather 1D view getBytes mismatch");

        // Bind the 1D view in a render pass (exercises sampledDescriptor desc.type).
        auto* rtDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:16 height:16 mipmapped:NO];
        rtDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        rtDesc.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [device newTextureWithDescriptor:rtDesc];
        auto pipeline = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm, false, false, false);
        auto queue = [device newCommandQueue];
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm87 render encoder");
        [enc setRenderPipelineState:pipeline];
        [enc setFragmentTexture:view1d atIndex:0];
        [enc setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared]
                      offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
        require(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil,
                "dm87 render pass with 1D view failed");
    }

    // Part 2: Multi-slice 1DArray(4) -> 1D slice selection, nested 1DArray -> 1D, and 1D -> 1DArray.
    {
        auto* desc = [MTLTextureDescriptor new];
        desc.textureType = MTLTextureType1DArray;
        desc.pixelFormat = MTLPixelFormatRGBA16Float;
        desc.width = 64;
        desc.height = 1;
        desc.depth = 1;
        desc.mipmapLevelCount = 1;
        desc.arrayLength = 4;
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;

        id<MTLTexture> arr = [device newTextureWithDescriptor:desc];
        require(arr != nil, "dm87 4-slice 1DArray");
        std::vector<uint16_t> sliceData[4];
        for (NSUInteger s = 0; s < 4; ++s) {
            sliceData[s].resize(64 * 4);
            for (size_t i = 0; i < 64 * 4; ++i)
                sliceData[s][i] = uint16_t(((s + 1) << 12) | (i & 0x0fffu));
            [arr replaceRegion:MTLRegionMake1D(0, 64) mipmapLevel:0 slice:s
                     withBytes:sliceData[s].data() bytesPerRow:0 bytesPerImage:0];
        }

        id<MTLTexture> slice2 = [arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float
                                                       textureType:MTLTextureType1D
                                                            levels:NSMakeRange(0, 1)
                                                            slices:NSMakeRange(2, 1)];
        require(slice2 != nil && slice2.textureType == MTLTextureType1D && slice2.arrayLength == 1,
                "dm87 1DArray slice 2 -> 1D view");
        std::vector<uint16_t> got(64 * 4, 0);
        [slice2 getBytes:got.data() bytesPerRow:0 bytesPerImage:0
              fromRegion:MTLRegionMake1D(0, 64) mipmapLevel:0 slice:0];
        require(got == sliceData[2], "dm87 slice 2 1D view content mismatch");

        id<MTLTexture> subArr = [arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float
                                                       textureType:MTLTextureType1DArray
                                                            levels:NSMakeRange(0, 1)
                                                            slices:NSMakeRange(1, 2)];
        require(subArr != nil && subArr.textureType == MTLTextureType1DArray && subArr.arrayLength == 2,
                "dm87 1DArray sub-range view");
        id<MTLTexture> nested = [subArr newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float
                                                          textureType:MTLTextureType1D
                                                               levels:NSMakeRange(0, 1)
                                                               slices:NSMakeRange(1, 1)];
        require(nested != nil && nested.textureType == MTLTextureType1D, "dm87 nested 1D view");
        std::fill(got.begin(), got.end(), 0);
        [nested getBytes:got.data() bytesPerRow:0 bytesPerImage:0
              fromRegion:MTLRegionMake1D(0, 64) mipmapLevel:0 slice:0];
        require(got == sliceData[2], "dm87 nested 1D view content mismatch");

        // 1D -> 1DArray promotion (valid in Metal).
        auto* d1Desc = [MTLTextureDescriptor new];
        d1Desc.textureType = MTLTextureType1D;
        d1Desc.pixelFormat = MTLPixelFormatRGBA16Float;
        d1Desc.width = 64;
        d1Desc.height = 1;
        d1Desc.depth = 1;
        d1Desc.mipmapLevelCount = 1;
        d1Desc.arrayLength = 1;
        d1Desc.usage = MTLTextureUsageShaderRead;
        d1Desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> plain1d = [device newTextureWithDescriptor:d1Desc];
        require(plain1d != nil, "dm87 plain 1D texture");
        [plain1d replaceRegion:MTLRegionMake1D(0, 64) mipmapLevel:0 slice:0
                     withBytes:sliceData[3].data() bytesPerRow:0 bytesPerImage:0];
        id<MTLTexture> asArr = [plain1d newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float
                                                          textureType:MTLTextureType1DArray
                                                               levels:NSMakeRange(0, 1)
                                                               slices:NSMakeRange(0, 1)];
        require(asArr != nil && asArr.textureType == MTLTextureType1DArray && asArr.arrayLength == 1,
                "dm87 1D -> 1DArray view");
        std::fill(got.begin(), got.end(), 0);
        [asArr getBytes:got.data() bytesPerRow:0 bytesPerImage:0
             fromRegion:MTLRegionMake1D(0, 64) mipmapLevel:0 slice:0];
        require(got == sliceData[3], "dm87 1D -> 1DArray content mismatch");

        // Negative checks: multi-slice 1D view, 1D <-> 2D cross-dimension views must be refused.
        require([arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float
                                       textureType:MTLTextureType1D
                                            levels:NSMakeRange(0, 1)
                                            slices:NSMakeRange(0, 2)] == nil,
                "dm87 1D view with 2 slices must be refused");
        require([plain1d newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float
                                           textureType:MTLTextureType2D
                                                levels:NSMakeRange(0, 1)
                                                slices:NSMakeRange(0, 1)] == nil,
                "dm87 1D -> 2D view must be refused");

        auto* d2Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                          width:64 height:1 mipmapped:NO];
        d2Desc.usage = MTLTextureUsageShaderRead;
        d2Desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> plain2d = [device newTextureWithDescriptor:d2Desc];
        require(plain2d != nil, "dm87 plain 2D texture");
        require([plain2d newTextureViewWithPixelFormat:MTLPixelFormatRGBA16Float
                                           textureType:MTLTextureType1D
                                                levels:NSMakeRange(0, 1)
                                                slices:NSMakeRange(0, 1)] == nil,
                "dm87 2D -> 1D view must be refused");
    }

    puts("dm87 1D/1DArray texture views and render sampling passed");
}

} // namespace dm87Fixture

static void dm87(id<MTLDevice> device, char** argv)
{
    id<MTLLibrary> graphics = library(device, argv[2]);
    dm87Fixture::run(device, graphics);
}
