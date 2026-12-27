// SPDX-License-Identifier: MIT
// Runs scenes.hpp on this Mac's own GPU: the expected images are Metal's, not only ours.
//   mac_reference draws.metal
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstdio>
#include <cstring>

#include "scenes.hpp"

namespace {

int run(id<MTLDevice> device, id<MTLLibrary> library, id<MTLCommandQueue> queue, const scenes::Scene& scene)
{
    NSError* error = nil;
    const auto target = [&](scenes::Format format, uint32_t samples, MTLStorageMode storage) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(format)
                                                                                    width:scene.width height:scene.height mipmapped:NO];
        d.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        d.sampleCount = samples;
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = storage;
        return [device newTextureWithDescriptor:d];
    };
    const bool multisampled = scene.samples > 1;
    id<MTLTexture> color = scene.color ? target(scene.color, scene.samples, multisampled ? MTLStorageModePrivate : MTLStorageModeShared) : nil;
    id<MTLTexture> image = multisampled && scene.color ? target(scene.color, 1, MTLStorageModeShared) : color;
    id<MTLTexture> depth = scene.depth ? target(scene.depth, scene.samples, MTLStorageModePrivate) : nil;
    id<MTLTexture> stencil = scene.stencil ? target(scenes::stencil8, scene.samples, MTLStorageModePrivate) : nil;
    id<MTLBuffer> stored = [device newBufferWithLength:std::max<size_t>(scene.stored.size() * 4, 4096) options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> commands = [queue commandBuffer];
    for (const auto& pass : scene.passes) {
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor new];
        if (color) {
            rp.colorAttachments[0].texture = color;
            rp.colorAttachments[0].loadAction = MTLLoadAction(pass.color_load);
            rp.colorAttachments[0].storeAction = MTLStoreAction(pass.color_store);
            rp.colorAttachments[0].clearColor = MTLClearColorMake(scene.clear_color[0], scene.clear_color[1], scene.clear_color[2], scene.clear_color[3]);
            if (pass.color_store >= scenes::resolve)
                rp.colorAttachments[0].resolveTexture = image;
        } else {
            rp.renderTargetWidth = scene.width, rp.renderTargetHeight = scene.height;
            rp.defaultRasterSampleCount = scene.samples;
        }
        if (depth) {
            rp.depthAttachment.texture = depth;
            rp.depthAttachment.loadAction = MTLLoadAction(pass.depth_load);
            rp.depthAttachment.storeAction = MTLStoreAction(pass.depth_store);
            rp.depthAttachment.clearDepth = scene.clear_depth;
        }
        if (stencil) {
            rp.stencilAttachment.texture = stencil;
            rp.stencilAttachment.loadAction = MTLLoadAction(pass.stencil_load);
            rp.stencilAttachment.storeAction = MTLStoreAction(pass.stencil_store);
            rp.stencilAttachment.clearStencil = scene.clear_stencil;
        }
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:rp];
        for (const auto& draw : pass.draws) {
            MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [library newFunctionWithName:@(draw.vertex)];
            pd.fragmentFunction = draw.fragment ? [library newFunctionWithName:@(draw.fragment)] : nil;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormat(scene.color);
            pd.depthAttachmentPixelFormat = MTLPixelFormat(scene.depth);
            pd.stencilAttachmentPixelFormat = scene.stencil ? MTLPixelFormatStencil8 : MTLPixelFormatInvalid;
            pd.rasterSampleCount = scene.samples;
            pd.rasterizationEnabled = draw.rasterizes;
            id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
            if (!pipeline)
                return [encoder endEncoding], std::printf("FAIL %s: %s\n", scene.name.c_str(), error.localizedDescription.UTF8String), 1;
            [encoder setRenderPipelineState:pipeline];
            MTLDepthStencilDescriptor* ds = [MTLDepthStencilDescriptor new];
            ds.depthCompareFunction = MTLCompareFunction(draw.depth);
            ds.depthWriteEnabled = draw.depth_write;
            if (draw.stencil) {
                const auto face = [](const scenes::Face& f) {
                    MTLStencilDescriptor* s = [MTLStencilDescriptor new];
                    s.stencilCompareFunction = MTLCompareFunction(f.compare);
                    s.stencilFailureOperation = MTLStencilOperation(f.stencil_fail);
                    s.depthFailureOperation = MTLStencilOperation(f.depth_fail);
                    s.depthStencilPassOperation = MTLStencilOperation(f.pass);
                    s.readMask = f.read_mask, s.writeMask = f.write_mask;
                    return s;
                };
                ds.frontFaceStencil = face(draw.front), ds.backFaceStencil = face(draw.back);
            }
            [encoder setDepthStencilState:[device newDepthStencilStateWithDescriptor:ds]];
            [encoder setStencilFrontReferenceValue:draw.front_reference backReferenceValue:draw.back_reference];
            [encoder setCullMode:MTLCullMode(draw.cull)];
            [encoder setFrontFacingWinding:MTLWinding(draw.winding)];
            [encoder setVertexBuffer:[device newBufferWithBytes:draw.corners.data() length:draw.corners.size() * sizeof(scenes::Corner) options:0] offset:0 atIndex:0];
            [encoder setVertexBuffer:stored offset:0 atIndex:1];
            [encoder setFragmentBuffer:stored offset:0 atIndex:1];
            if (draw.indices.empty()) {
                [encoder drawPrimitives:MTLPrimitiveType(draw.primitive) vertexStart:draw.start vertexCount:draw.count
                          instanceCount:draw.instances baseInstance:draw.base_instance];
            } else {
                std::vector<uint16_t> narrow(draw.indices.begin(), draw.indices.end());
                const void* bytes = draw.index_bytes == 2 ? (const void*)narrow.data() : draw.indices.data();
                id<MTLBuffer> indices = [device newBufferWithBytes:bytes length:draw.indices.size() * draw.index_bytes options:0];
                [encoder drawIndexedPrimitives:MTLPrimitiveType(draw.primitive) indexCount:draw.indices.size()
                                     indexType:draw.index_bytes == 2 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32 indexBuffer:indices
                             indexBufferOffset:0 instanceCount:draw.instances baseVertex:draw.base_vertex baseInstance:draw.base_instance];
            }
        }
        [encoder endEncoding];
    }
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.error)
        return std::printf("FAIL %s: %s\n", scene.name.c_str(), commands.error.localizedDescription.UTF8String), 1;

    unsigned wrong = 0;
    if (image) {
        const unsigned bytes = scene.color == scenes::rgba32_float ? 16 : 4;
        std::vector<uint8_t> pixels(size_t(scene.width) * scene.height * bytes);
        [image getBytes:pixels.data() bytesPerRow:scene.width * bytes fromRegion:MTLRegionMake2D(0, 0, scene.width, scene.height) mipmapLevel:0];
        for (uint32_t y = 0; y < scene.height; ++y)
            for (uint32_t x = 0; x < scene.width; ++x) {
                const uint8_t* at = pixels.data() + (size_t(y) * scene.width + x) * bytes;
                scenes::Color got;
                if (bytes == 16)
                    std::memcpy(got.data(), at, 16);
                else
                    for (int c = 0; c < 4; ++c)
                        got[c] = float(at[scene.color == scenes::bgra8_srgb && c < 3 ? 2 - c : c]) / 255;
                const auto want = scene.image(x, y);
                bool same = true;
                for (int c = 0; c < 4; ++c)
                    same &= got[c] == want[c] || std::fabs(got[c] - want[c]) <= scene.tolerance;
                if (!same && ++wrong <= 4)
                    std::printf("  %s (%u, %u): %g %g %g %g, expected %g %g %g %g\n", scene.name.c_str(), x, y, got[0], got[1], got[2], got[3],
                                want[0], want[1], want[2], want[3]);
            }
    }
    const auto* words = static_cast<const uint32_t*>(stored.contents);
    for (size_t i = 0; i < scene.stored.size(); ++i)
        if (words[i] != scene.stored[i] && ++wrong <= 4)
            std::printf("  %s word %zu: %u, expected %u\n", scene.name.c_str(), i, words[i], scene.stored[i]);
    std::printf("%s %s%s\n", wrong ? "FAIL" : "ok  ", scene.name.c_str(), wrong ? (" (" + std::to_string(wrong) + " wrong)").c_str() : "");
    return wrong != 0;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc != 2)
        return std::fprintf(stderr, "usage: mac_reference draws.metal\n"), 2;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError* error = nil;
        NSString* source = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&error];
        id<MTLLibrary> library = source ? [device newLibraryWithSource:source options:nil error:&error] : nil;
        if (!library)
            return std::fprintf(stderr, "%s\n", error.localizedDescription.UTF8String), 2;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const auto all = scenes::all();
        int failed = 0;
        for (const auto& scene : all)
            failed += run(device, library, queue, scene);
        std::printf("%zu scenes on %s, %d wrong\n", all.size(), device.name.UTF8String, failed);
        return failed != 0;
    }
}
