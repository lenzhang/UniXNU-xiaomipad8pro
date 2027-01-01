/* SPDX-License-Identifier: GPL-2.0-or-later
 * debug-library-check: do shaders built with debug information draw what the same shaders draw without (W-574).
 *
 * The program holds three builds of debug-library-check.metal: without debug information, with variables and types (metal -g) and
 * with lines and the source (-gline-tables-only -frecord-sources). Each draws one 64x64 picture with four samples, resolves it
 * with a kernel and composites it. The pictures must be the same, byte for byte, and the first must not be empty. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>

enum { side = 64, samples = 4 };
struct settings { float color[4]; float offset[2]; uint32_t samples; uint32_t padding; };

static NSData *draw(id<MTLDevice> device, const char *section, NSString **step, NSError **error)
{
    unsigned long size = 0;
    const uint8_t *bytes = getsectiondata(&_mh_execute_header, "__DATA", section, &size);
    *step = @"library";
    id<MTLLibrary> library = [device newLibraryWithData:dispatch_data_create(bytes, size, nil, ^{}) error:error];
    if (!library) return nil;
    *step = @"compute pipeline average_resolve";
    id<MTLComputePipelineState> resolve =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"average_resolve"] error:error];
    if (!resolve) return nil;
    id<MTLRenderPipelineState> pipelines[2];
    NSString *names[2] = {@"shape", @"composite"};
    for (int i = 0; i < 2; i++) {
        *step = [@"render pipeline " stringByAppendingString:names[i]];
        MTLRenderPipelineDescriptor *of = [MTLRenderPipelineDescriptor new];
        of.vertexFunction = [library newFunctionWithName:[names[i] stringByAppendingString:@"_vertex"]];
        of.fragmentFunction = [library newFunctionWithName:[names[i] stringByAppendingString:@"_fragment"]];
        of.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        of.rasterSampleCount = i ? 1 : samples;
        if (!(pipelines[i] = [device newRenderPipelineStateWithDescriptor:of error:error])) return nil;
    }

    *step = @"command buffer";
    MTLTextureDescriptor *of = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:side height:side
                                                                             mipmapped:NO];
    of.storageMode = MTLStorageModePrivate;
    of.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> resolved = [device newTextureWithDescriptor:of], composed = [device newTextureWithDescriptor:of];
    of.textureType = MTLTextureType2DMultisample;
    of.sampleCount = samples;
    of.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> drawn = [device newTextureWithDescriptor:of];
    id<MTLBuffer> picture = [device newBufferWithLength:side * side * 4 options:MTLResourceStorageModeShared];
    const struct settings settings = {{1, 0.75f, 0.5f, 1}, {0.1f, -0.05f}, samples, 0};

    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    for (int i = 0; i < 2; i++) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = i ? composed : drawn;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0.25, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
        [render setRenderPipelineState:pipelines[i]];
        if (i) [render setFragmentTexture:resolved atIndex:0];
        else [render setVertexBytes:&settings length:sizeof settings atIndex:0];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render endEncoding];
        if (i) break;
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        [compute setComputePipelineState:resolve];
        [compute setTexture:drawn atIndex:0];
        [compute setTexture:resolved atIndex:1];
        [compute setBytes:&settings length:sizeof settings atIndex:0];
        [compute dispatchThreads:MTLSizeMake(side, side, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [compute endEncoding];
    }
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:composed sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                 toBuffer:picture destinationOffset:0 destinationBytesPerRow:side * 4 destinationBytesPerImage:side * side * 4];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) {
        *error = commands.error;
        return nil;
    }
    return [NSData dataWithBytes:picture.contents length:picture.length];
}

int main(void)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return puts("FAIL no Metal device"), 2;
        printf("device %s, %s\n", device.name.UTF8String, [NSBundle bundleForClass:[(id)device class]].bundlePath.UTF8String);
        static const char *const sections[3] = {"plain", "variables", "lines"};
        NSData *first = nil;
        int bad = 0;
        for (int i = 0; i < 3; i++) {
            NSString *step = nil;
            NSError *error = nil;
            NSData *picture = draw(device, sections[i], &step, &error);
            if (!picture) {
                printf("FAIL %s: %s: %s\n", sections[i], step.UTF8String, error.localizedDescription.UTF8String ?: "no error text");
                bad++;
                continue;
            }
            const uint32_t *pixels = picture.bytes;
            unsigned shape = 0, wrong = 0;
            for (unsigned p = 0; p < side * side; p++) {
                shape += pixels[p] != pixels[side - 1];   /* the upper right corner is outside the triangle */
                wrong += first && pixels[p] != ((const uint32_t *)first.bytes)[p];
            }
            /* The triangle's legs are the target's side, so it covers somewhat less than half of it. */
            const int good = first ? !wrong : shape > side * side / 4 && shape < side * side * 3 / 4;
            printf("%s %s: shape=%u wrong=%u\n", good ? "PASS" : "FAIL", sections[i], shape, wrong);
            bad += !good;
            if (!i) first = picture;
        }
        printf("%s debug-library\n", bad ? "FAIL" : "PASS");
        return bad != 0;
    }
}
