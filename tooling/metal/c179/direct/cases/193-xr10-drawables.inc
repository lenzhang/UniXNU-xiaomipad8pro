/* SPDX-License-Identifier: MIT */
// dm-193: supportsExtendedXR10Formats YES: a CAMetalLayer of each extended-range format (MTL 552-555) on the Direct
// device gives drawables as it does on this Mac's own GPU: the same IOSurface format, usage and texture format. A pass
// into one (Clear, then a blended draw) and its present complete, and Core Animation's side, a second texture over the
// drawable's surface, samples it in place. The rendered values are the probe rows cap.xr10.*.

namespace dm193Fixture {

CAMetalLayer* layerOf(id<MTLDevice> device, NSUInteger format, BOOL framebufferOnly)
{
    CAMetalLayer* layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormat(format);
    layer.wantsExtendedDynamicRangeContent = YES;
    layer.drawableSize = CGSizeMake(64, 48);
    layer.frame = CGRectMake(0, 0, 64, 48);
    layer.framebufferOnly = framebufferOnly;
    return layer;
}

std::array<unsigned long, 6> facts(id<CAMetalDrawable> drawable)
{
    id<MTLTexture> t = drawable.texture;
    IOSurfaceRef s = t.iosurface;
    return {(unsigned long)t.pixelFormat, (unsigned long)t.usage, (unsigned long)t.width, (unsigned long)t.height,
            s ? IOSurfaceGetPixelFormat(s) : 0ul, s ? (unsigned long)IOSurfaceGetBytesPerElement(s) : 0ul};
}

} // namespace dm193Fixture

static void dm193(id<MTLDevice> device, char** argv)
{
    using namespace dm193Fixture;
    id<MTLDevice> system = MTLCreateSystemDefaultDevice();
    require(system != nil && ![NSStringFromClass(object_getClass(system)) containsString:@"NAMDirect"],
            "dm193 needs the real system device as the oracle");
    const bool answered = [[(id)device valueForKey:@"supportsExtendedXR10Formats"] boolValue];
    require(answered == [device supportsFamily:MTLGPUFamilyApple2], "dm193 extended-range drawables are answered with Apple2");
    if (!answered) {
        puts("dm-193: without Apple2 WindowServer cannot show an extended-range drawable, so none is offered");
        return;
    }
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    const std::array<float, 16 * 8> cells{};
    for (const NSUInteger format : {552u, 553u, 554u, 555u}) {
        for (const BOOL framebufferOnly : {YES, NO}) {
            id<CAMetalDrawable> theirs = [layerOf(system, format, framebufferOnly) nextDrawable];
            auto* layer = layerOf(device, format, framebufferOnly);
            id<CAMetalDrawable> ours = [layer nextDrawable];
            require(theirs && ours, "dm193 both devices give an extended-range drawable");
            const auto a = facts(theirs), b = facts(ours);
            printf("dm193 format %lu framebufferOnly=%d system=%lu,0x%lx,%lux%lu,%08lx,%lu direct=%lu,0x%lx,%lux%lu,%08lx,%lu\n",
                   (unsigned long)format, framebufferOnly, a[0], a[1], a[2], a[3], a[4], a[5], b[0], b[1], b[2], b[3], b[4], b[5]);
            require(a == b, "dm193 a Direct drawable has the system drawable's format, usage, size and surface format");

            auto* desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = [shaders newFunctionWithName:@"dual_source_vs"];
            desc.fragmentFunction = [shaders newFunctionWithName:@"dual_source_first_fs"];
            require(desc.vertexFunction && desc.fragmentFunction, "dm193 functions");
            auto* color = desc.colorAttachments[0];
            color.pixelFormat = MTLPixelFormat(format);
            color.blendingEnabled = YES;
            color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            NSError* error = nil;
            auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
            require(state, error.localizedDescription.UTF8String ?: "dm193 pipeline");
            auto commands = [queue commandBuffer];
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = ours.texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(1.2, -0.5, 0, 1);
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:state];
            [encoder setVertexBytes:cells.data() length:sizeof(cells) atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:16];
            [encoder endEncoding];
            [commands presentDrawable:ours];
            [commands commit];
            [commands waitUntilCompleted];
            require(commands.status == MTLCommandBufferStatusCompleted,
                    commands.error.localizedDescription.UTF8String ?: "dm193 the pass into the drawable completes");

            auto* view = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(format) width:64 height:48 mipmapped:NO];
            view.usage = MTLTextureUsageShaderRead;
            require([device newTextureWithDescriptor:view iosurface:ours.texture.iosurface plane:0],
                    "dm193 the compositor's texture over the drawable's surface");
        }
    }
    printf("dm-193: extended-range layer drawables equal the system device's, render and present\n");
}
