/* SPDX-License-Identifier: MIT */

// Photo Booth (Step 75) hands Core Image its CAMetalLayer drawables: each effect layer is
// `framebufferOnly = NO`, cleared in the app's own render pass and then rendered by
// `-[CIContext render:toMTLTexture:commandBuffer:bounds:colorSpace:]`. Core Animation asks the
// device for each drawable with `newTextureWithDescriptor:iosurface:plane:` and a private descriptor
// whose usage is MTLTextureUsageUnknown and whose isDrawable is YES (measured on the system device
// of this Mac, 2026-12-19; with framebufferOnly YES it writes RenderTarget into the descriptor).
// The system's texture answers 0x17 for such a descriptor (ShaderRead | ShaderWrite | RenderTarget |
// PixelFormatView). Direct answered the descriptor's Unknown, and `-[CIRenderDestination
// initWithMTLTexture:commandBuffer:]` (which reads depth, textureType and usage) refused every
// destination: "texture usage must include MTLTextureUsageShaderWrite. The destination is nil.".
// This case requires Direct's usage answers and Core Image's destination verdicts to equal the
// system device's for the same creation calls, and runs the real Core Image render into a Direct
// drawable. (The host mock records GPU work but does not run shaders, so there is no pixel oracle.)

#include <algorithm>
#include <iterator>

namespace dm101Fixture {

IOSurfaceRef makeSurface()
{
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString*)kIOSurfaceWidth: @16,
        (__bridge NSString*)kIOSurfaceHeight: @16,
        (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString*)kIOSurfacePixelFormat: @80, // BGRA8Unorm
    });
}

id<MTLTexture> textureWithUsage(id<MTLDevice> device, IOSurfaceRef surface, MTLTextureUsage usage)
{
    auto* descriptor = [MTLTextureDescriptor new];
    descriptor.pixelFormat = MTLPixelFormatBGRA8Unorm;
    descriptor.width = 16;
    descriptor.height = 16;
    descriptor.usage = usage;
    return surface ? [device newTextureWithDescriptor:descriptor iosurface:surface plane:0] :
                     [device newTextureWithDescriptor:descriptor];
}

CAMetalLayer* makeLayer(id<MTLDevice> device, BOOL framebufferOnly)
{
    CAMetalLayer* layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = CGSizeMake(64, 64);
    layer.frame = CGRectMake(0, 0, 32, 32);
    layer.contentsScale = 2;
    layer.framebufferOnly = framebufferOnly;
    return layer;
}

unsigned long textureUsage(id<MTLTexture> texture)
{
    return texture ? (unsigned long)texture.usage : 0xdead;
}

// What Core Image's own gate decides for a texture: non-nil is a destination it will render into.
bool coreImageAccepts(id<MTLTexture> texture, id<MTLCommandBuffer> commands)
{
    Class cls = NSClassFromString(@"CIRenderDestination");
    require(cls != Nil && [cls instancesRespondToSelector:@selector(initWithMTLTexture:commandBuffer:)],
            "dm101 CIRenderDestination initWithMTLTexture:commandBuffer:");
    @autoreleasepool {
        return [[cls alloc] initWithMTLTexture:texture commandBuffer:commands] != nil;
    }
}

} // namespace dm101Fixture

static void dm101(id<MTLDevice> device, char**)
{
    id<MTLDevice> system = MTLCreateSystemDefaultDevice();
    require(system != nil && ![NSStringFromClass(object_getClass(system)) containsString:@"NAMDirect"],
            "dm101 needs the real system device as the oracle");
    using namespace dm101Fixture;

    // The same creation calls on both devices: a plain and an IOSurface texture whose descriptor is
    // left at MTLTextureUsageUnknown, and a CAMetalLayer drawable with framebufferOnly NO and YES.
    IOSurfaceRef surface = makeSurface();
    require(surface != nullptr, "dm101 IOSurface");
    id<MTLTexture> systemTextures[] = {textureWithUsage(system, nullptr, MTLTextureUsageUnknown),
                                       textureWithUsage(system, surface, MTLTextureUsageUnknown)};
    id<MTLTexture> directTextures[] = {textureWithUsage(device, nullptr, MTLTextureUsageUnknown),
                                       textureWithUsage(device, surface, MTLTextureUsageUnknown)};
    id<CAMetalDrawable> systemLayerDrawable = [makeLayer(system, NO) nextDrawable];
    id<CAMetalDrawable> systemOnlyDrawable = [makeLayer(system, YES) nextDrawable];
    id<CAMetalDrawable> drawable = [makeLayer(device, NO) nextDrawable];
    id<CAMetalDrawable> framebufferOnly = [makeLayer(device, YES) nextDrawable];
    require(systemLayerDrawable && systemOnlyDrawable && directTextures[0] && directTextures[1] && drawable &&
                framebufferOnly,
            "dm101 both devices created every texture");

    // 1. Core Image's destination gate for these textures: the check Photo Booth failed.
    id<MTLCommandQueue> systemQueue = [system newCommandQueue];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> systemCommands = [systemQueue commandBuffer];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLTexture> directRead = textureWithUsage(device, nullptr, MTLTextureUsageShaderRead);
    id<MTLTexture> systemRead = textureWithUsage(system, nullptr, MTLTextureUsageShaderRead);
    const bool verdicts[][2] = {
        {coreImageAccepts(drawable.texture, commands), coreImageAccepts(systemLayerDrawable.texture, systemCommands)},
        {coreImageAccepts(directTextures[1], commands), coreImageAccepts(systemTextures[1], systemCommands)},
        {coreImageAccepts(framebufferOnly.texture, commands), coreImageAccepts(systemOnlyDrawable.texture, systemCommands)},
        {coreImageAccepts(directRead, commands), coreImageAccepts(systemRead, systemCommands)},
    };
    printf("dm101 Core Image destination: drawable direct=%d system=%d, surface direct=%d system=%d, "
           "framebuffer-only drawable direct=%d system=%d, shader-read direct=%d system=%d\n",
           verdicts[0][0], verdicts[0][1], verdicts[1][0], verdicts[1][1], verdicts[2][0], verdicts[2][1],
           verdicts[3][0], verdicts[3][1]);
    require(verdicts[0][1] && verdicts[1][1] && !verdicts[2][1] && !verdicts[3][1],
            "dm101 Core Image accepts the system's unknown-usage textures and refuses the others");
    for (const auto& pair : verdicts)
        require(pair[0] == pair[1], "dm101 Core Image must accept and refuse the same Direct textures as the system's");

    // 2. Why: the texture's usage answers.
    const unsigned long systemUsages[] = {textureUsage(systemTextures[0]), textureUsage(systemTextures[1]),
                                          textureUsage(systemLayerDrawable.texture), textureUsage(systemOnlyDrawable.texture)};
    const unsigned long directUsages[] = {textureUsage(directTextures[0]), textureUsage(directTextures[1]),
                                          textureUsage(drawable.texture), textureUsage(framebufferOnly.texture)};
    printf("dm101 usage (plain, IOSurface, drawable, framebuffer-only drawable): system=0x%lx,0x%lx,0x%lx,0x%lx "
           "direct=0x%lx,0x%lx,0x%lx,0x%lx\n",
           systemUsages[0], systemUsages[1], systemUsages[2], systemUsages[3],
           directUsages[0], directUsages[1], directUsages[2], directUsages[3]);
    require(systemUsages[0] == systemUsages[1] && systemUsages[0] == systemUsages[2] &&
                systemUsages[0] & MTLTextureUsageShaderWrite && systemUsages[0] != MTLTextureUsageShaderWrite &&
                systemUsages[3] == MTLTextureUsageRenderTarget,
            "dm101 the system device resolves an unknown usage for plain, IOSurface and drawable textures alike");
    require(std::equal(std::begin(directUsages), std::end(directUsages), systemUsages),
            "dm101 Direct must answer the system device's texture usage for an unknown descriptor usage");
    // A view answers its parent's usage, and an explicit usage is answered as given.
    const unsigned long systemView =
        textureUsage([systemLayerDrawable.texture newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm]);
    require(textureUsage([drawable.texture newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm]) == systemView &&
                systemView == systemUsages[2],
            "dm101 a Direct view answers its parent's usage");
    const MTLTextureUsage explicitUsages[] = {MTLTextureUsage(0), MTLTextureUsage(MTLTextureUsageShaderWrite),
                                               MTLTextureUsage(MTLTextureUsageRenderTarget),
                                               MTLTextureUsage(MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView)};
    for (const MTLTextureUsage usage : explicitUsages)
        require(textureUsage(textureWithUsage(device, nullptr, usage)) ==
                    textureUsage(textureWithUsage(system, nullptr, usage)),
                "dm101 an explicit usage is answered as the system answers it");

    // 3. Photo Booth's render: the app's clear pass, then Core Image into the same drawable texture.
    CIContext* context = [CIContext contextWithMTLCommandQueue:queue
                                                       options:@{kCIContextCacheIntermediates: @NO}];
    require(context != nil, "dm101 CIContext over Direct");
    CIImage* image = [[CIImage imageWithColor:[CIColor colorWithRed:0.8 green:0.2 blue:0.1 alpha:1.0]]
        imageByCroppingToRect:CGRectMake(0, 0, 64, 64)];
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];

    const auto before = readStats();
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    [context render:image toMTLTexture:drawable.texture commandBuffer:commands bounds:CGRectMake(0, 0, 64, 64)
                  colorSpace:space];
    CGColorSpaceRelease(space);
    [commands commit];
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted && !commands.error,
            "dm101 the Core Image command buffer completed on Direct");
    const auto after = readStats();
    printf("dm101 Core Image into a Direct drawable: +%u render passes, +%u draws, +%u dispatches, +%u blits\n",
           after.renders - before.renders, after.draws - before.draws, after.dispatches - before.dispatches,
           after.blits - before.blits);
    require((after.draws - before.draws) + (after.dispatches - before.dispatches) > 0,
            "dm101 Core Image must accept the Direct drawable as its destination and submit GPU work");
    puts("dm101-drawable-usage: Direct answers the system's texture usage and Core Image renders into a Direct drawable");
}
