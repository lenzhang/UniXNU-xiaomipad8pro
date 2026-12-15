/* SPDX-License-Identifier: MIT */
#include "kernels/generate_mipmaps_spv.h"

struct DirectTextureRegion {
    render::BufferView buffer;
    uint32_t pitch;
    uint32_t rowBytes;
};

struct DirectMipmapParams {
    uint32_t src_w;
    uint32_t src_h;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t src_pitch_words;
    uint32_t dst_pitch_words;
    uint32_t format;
    uint32_t reserved;
};
static_assert(sizeof(DirectMipmapParams) == 32);

struct DirectMipmapFormat {
    uint32_t code;
    uint32_t pixelsPerThread;
};

static DirectMipmapFormat directMipmapFormat(MTLPixelFormat format)
{
    switch (format) {
    case MTLPixelFormatR8Unorm:          return {1u, 4u};
    case MTLPixelFormatRG8Unorm:         return {2u, 2u};
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatBGRA8Unorm:       return {3u, 1u};
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatBGRA8Unorm_sRGB:  return {4u, 1u};
    case MTLPixelFormatBGR10A2Unorm:     return {5u, 1u};
    case MTLPixelFormatBGR10_XR:         return {6u, 1u};
    case MTLPixelFormatBGRA10_XR:        return {7u, 1u};
    case MTLPixelFormatR16Float:         return {8u, 2u};
    case MTLPixelFormatRG16Float:        return {9u, 1u};
    case MTLPixelFormatRGBA16Float:      return {10u, 1u};
    case MTLPixelFormatR32Float:         return {11u, 1u};
    case MTLPixelFormatRG32Float:        return {12u, 1u};
    case MTLPixelFormatRGBA32Float:      return {13u, 1u};
    default:
        throw std::invalid_argument("Direct generateMipmaps requires a filterable color pixel format");
    }
}

static native::Pipeline directMipmapPipeline(native::Engine& engine)
{
    [[clang::no_destroy]] static std::mutex mutex;
    [[clang::no_destroy]] static std::pair<native::Engine*, native::Pipeline> cached;
    std::lock_guard lock(mutex);
    if (cached.first != &engine || !cached.second) {
        cached.second = engine.compile(kGenerateMipmapsSpirv, "main");
        cached.first = &engine;
    }
    return cached.second;
}

struct DirectMipmapStep {
    std::vector<render::Blit> precedingBlits;
    native::Engine::Batch batch;
};

static DirectTextureRegion directRegion(NAMDirectTexture* texture, NSUInteger level, NSUInteger slice,
                                        MTLOrigin origin, MTLSize size)
{
    if (!texture || !texture->backing || texture.sampleCount != 1 || origin.z || size.depth != 1)
        throw std::invalid_argument("Direct blit requires a backed single-sample two-dimensional texture");
    const auto surface = [texture renderSurface:level slice:slice];
    const auto& mip = texture->layout->mips()[level];
    if (surface.tiled || origin.x > mip.width || size.width > mip.width - origin.x ||
        origin.y > mip.height || size.height > mip.height - origin.y)
        throw std::out_of_range("Direct linear texture region is out of bounds");
    const auto pixel = directFormat(texture.pixelFormat).bytes;
    const uint64_t offset = surface.memory.offset + origin.y * surface.row_pitch + origin.x * pixel;
    const auto row = u32(size.width * pixel);
    const uint64_t bytes = size.height ? (size.height - 1) * surface.row_pitch + row : 0;
    return {{render::unwrap(texture->backing.get()), offset, bytes}, surface.row_pitch, row};
}

@interface NAMDirectBlitEncoder : NAMDirectEncoder <MTLBlitCommandEncoder>
@end

@implementation NAMDirectBlitEncoder {
    std::vector<render::Blit> _operations;
    std::vector<DirectMipmapStep> _mipmaps;
}
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)srcOffset
              toBuffer:(id<MTLBuffer>)destination destinationOffset:(NSUInteger)dstOffset size:(NSUInteger)size
{
    try {
        verifyObject((NAMDirectObject*)source, [NAMDirectBuffer class], self.device);
        verifyObject((NAMDirectObject*)destination, [NAMDirectBuffer class], self.device);
        if (!source || !destination || (srcOffset | dstOffset | size) % 4 ||
            srcOffset > source.length || size > source.length - srcOffset ||
            dstOffset > destination.length || size > destination.length - dstOffset)
            throw std::invalid_argument("invalid Direct buffer copy range");
        if (size)
            _operations.push_back({[(NAMDirectBuffer*)source viewAt:srcOffset length:size],
                                   [(NAMDirectBuffer*)destination viewAt:dstOffset length:size], u32(size)});
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value
{
    try {
        verifyObject((NAMDirectObject*)buffer, [NAMDirectBuffer class], self.device);
        if (!buffer || (range.location | range.length) % 4 || range.location > buffer.length ||
            range.length > buffer.length - range.location)
            throw std::invalid_argument("invalid Direct buffer fill range");
        if (range.length)
            _operations.push_back({{}, [(NAMDirectBuffer*)buffer viewAt:range.location length:range.length],
                                    u32(range.length), 1, 0, 0, value});
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)srcSlice sourceLevel:(NSUInteger)srcLevel
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
       destinationSlice:(NSUInteger)dstSlice destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrigin
{
    try {
        verifyObject((NAMDirectObject*)source, [NAMDirectTexture class], self.device);
        verifyObject((NAMDirectObject*)destination, [NAMDirectTexture class], self.device);
        const auto from = directRegion((NAMDirectTexture*)source, srcLevel, srcSlice, origin, size);
        const auto to = directRegion((NAMDirectTexture*)destination, dstLevel, dstSlice, dstOrigin, size);
        if (source.pixelFormat != destination.pixelFormat)
            throw std::invalid_argument("Direct blit requires matching texture pixel formats");
        _operations.push_back({from.buffer, to.buffer, from.rowBytes, u32(size.height), from.pitch, to.pitch});
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)copyFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination
{
    if (source.width != destination.width || source.height != destination.height ||
        source.arrayLength != destination.arrayLength || source.mipmapLevelCount != destination.mipmapLevelCount) {
        [self fail:@"Direct whole-texture blit requires matching dimensions"];
        return;
    }
    const auto zero = MTLOriginMake(0, 0, 0);
    for (NSUInteger slice = 0; slice < source.arrayLength; ++slice)
        for (NSUInteger level = 0; level < source.mipmapLevelCount; ++level)
            [self copyFromTexture:source sourceSlice:slice sourceLevel:level sourceOrigin:zero
                        sourceSize:MTLSizeMake(std::max(NSUInteger(1), source.width >> level),
                                               std::max(NSUInteger(1), source.height >> level), 1)
                         toTexture:destination destinationSlice:slice destinationLevel:level destinationOrigin:zero];
}
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)destination
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)pitch destinationBytesPerImage:(NSUInteger)image
{
    (void)image; // The native copy has one image.
    try {
        verifyObject((NAMDirectObject*)source, [NAMDirectTexture class], self.device);
        verifyObject((NAMDirectObject*)destination, [NAMDirectBuffer class], self.device);
        const auto from = directRegion((NAMDirectTexture*)source, level, slice, origin, size);
        if (!destination || offset > destination.length || (pitch && pitch < from.rowBytes))
            throw std::invalid_argument("invalid Direct texture-to-buffer blit");
        _operations.push_back({from.buffer, [(NAMDirectBuffer*)destination viewAt:offset length:0],
                               from.rowBytes, u32(size.height), from.pitch, u32(pitch)});
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)pitch
   sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
     destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
{
    (void)image;
    try {
        verifyObject((NAMDirectObject*)source, [NAMDirectBuffer class], self.device);
        verifyObject((NAMDirectObject*)destination, [NAMDirectTexture class], self.device);
        const auto to = directRegion((NAMDirectTexture*)destination, level, slice, origin, size);
        if (!source || offset > source.length || (pitch && pitch < to.rowBytes))
            throw std::invalid_argument("invalid Direct buffer-to-texture blit");
        _operations.push_back({[(NAMDirectBuffer*)source viewAt:offset length:0],
                               to.buffer, to.rowBytes, u32(size.height), u32(pitch), to.pitch});
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)destination
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)pitch destinationBytesPerImage:(NSUInteger)image
                options:(MTLBlitOption)options
{
    if (options != MTLBlitOptionNone) {
        [self fail:@"unsupported Direct texture blit option"];
        return;
    }
    [self copyFromTexture:source sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size
                 toBuffer:destination destinationOffset:offset destinationBytesPerRow:pitch destinationBytesPerImage:image];
}
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)pitch
   sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
     destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
               options:(MTLBlitOption)options
{
    if (options != MTLBlitOptionNone) {
        [self fail:@"unsupported Direct texture blit option"];
        return;
    }
    [self copyFromBuffer:source sourceOffset:offset sourceBytesPerRow:pitch sourceBytesPerImage:image sourceSize:size
               toTexture:destination destinationSlice:slice destinationLevel:level destinationOrigin:origin];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture
{
    if (self.ended) {
        [self fail:@"Direct blit encoder already ended"];
        return;
    }
    try {
        verifyObject((NAMDirectObject*)texture, [NAMDirectTexture class], self.device);
        auto* tex = (NAMDirectTexture*)texture;
        if (!tex || !tex->backing || !tex->layout || tex.sampleCount != 1)
            throw std::invalid_argument("Direct generateMipmaps requires a backed single-sample texture");
        if (tex.textureType != MTLTextureType2D && tex.textureType != MTLTextureType2DArray)
            throw std::invalid_argument("Direct generateMipmaps requires a 2D or 2D-array texture");
        const auto fmt = directMipmapFormat(tex.pixelFormat);
        const NSUInteger levels = tex.mipmapLevelCount;
        if (levels <= 1)
            return;
        const NSUInteger slices = tex.arrayLength;
        if (!slices)
            return;
        for (NSUInteger level = 0; level < levels; ++level) {
            const auto surface = [tex renderSurface:level slice:0];
            const auto& mip = tex->layout->mips()[level];
            if (surface.tiled)
                throw std::invalid_argument("Direct generateMipmaps requires linear texture layout");
            if ((surface.memory.offset | surface.row_pitch | surface.layer_stride | mip.slice_bytes) % 4 ||
                !mip.width || !mip.height || !mip.slice_bytes)
                throw std::invalid_argument("Direct generateMipmaps requires 4-byte aligned mip levels");
        }
        auto& engine = *gDirectDeviceState->backend->compute;
        const auto pipeline = directMipmapPipeline(engine);
        const auto backing = tex.heap ? directHeapView(tex.heap, tex->backing)
                                      : render::unwrap(tex->backing.get()).compute_binding(engine);
        native::Engine::Batch batch;
        batch.dispatches.reserve((levels - 1) * slices);
        for (NSUInteger level = 1; level < levels; ++level) {
            const auto& srcMip = tex->layout->mips()[level - 1];
            const auto& dstMip = tex->layout->mips()[level];
            const DirectMipmapParams params{
                srcMip.width, srcMip.height, dstMip.width, dstMip.height,
                srcMip.row_pitch / 4, dstMip.row_pitch / 4, fmt.code, 0u,
            };
            const auto inlineParams = engine.copy_inline(std::as_bytes(std::span(&params, 1)));
            const uint32_t dispatchW = (dstMip.width + fmt.pixelsPerThread - 1u) / fmt.pixelsPerThread;
            const native::Size groups{(dispatchW + 7u) / 8u, (dstMip.height + 7u) / 8u, 1u};
            for (NSUInteger slice = 0; slice < slices; ++slice) {
                const auto srcSurface = [tex renderSurface:level - 1 slice:slice];
                const auto dstSurface = [tex renderSurface:level slice:slice];
                native::Engine::Batch::Dispatch dispatch;
                dispatch.pipeline = pipeline;
                dispatch.groups = groups;
                dispatch.barrier_before = (level > 1 && slice == 0);
                dispatch.bindings = {
                    {0, backing, size_t(srcSurface.memory.offset), size_t(srcMip.slice_bytes)},
                    {1, backing, size_t(dstSurface.memory.offset), size_t(dstMip.slice_bytes)},
                    {2, {}, 0, sizeof(params), {}, inlineParams},
                };
                batch.dispatches.push_back(std::move(dispatch));
            }
        }
        [self.commandBuffer retainResource:tex];
        _mipmaps.push_back({std::move(_operations), std::move(batch)});
        _operations.clear();
    } catch (const std::exception& error) {
        [self fail:@(error.what())];
    }
}
- (void)synchronizeResource:(id<MTLResource>)resource
{
    // Command-buffer retirement invalidates writes to imported CPU pages.
    if (!resource || resource.device != self.device)
        [self fail:@"foreign Direct resource synchronization"];
}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
    if (slice >= texture.arrayLength || level >= texture.mipmapLevelCount)
        [self fail:@"invalid Direct texture synchronization"];
    else
        [self synchronizeResource:texture];
}
- (void)endEncoding
{
    if (![self finish])
        return;
    if (_mipmaps.empty()) {
        [self.commandBuffer endBlitEncoder:std::move(_operations)];
        _operations.clear();
        return;
    }
    auto steps = std::make_shared<std::vector<DirectMipmapStep>>(std::move(_mipmaps));
    auto trailing = std::make_shared<std::vector<render::Blit>>(std::move(_operations));
    _mipmaps.clear();
    _operations.clear();
    [self.commandBuffer endEncoder:^{
        auto runBlits = [](const std::vector<render::Blit>& blits) {
            if (blits.empty())
                return;
            auto& renderEngine = render::unwrap(gDirectDeviceState->backend->render);
            try {
                renderEngine.blit(blits);
                gDirectDeviceState->nativeBlits += blits.size();
            } catch (...) {
                gDirectDeviceState->lost = renderEngine.lost();
                throw;
            }
        };
        for (const auto& step : *steps) {
            runBlits(step.precedingBlits);
            if (!step.batch.dispatches.empty()) {
                DirectComputeWindow window;
                try {
                    window.issue(step.batch);
                    window.drain();
                } catch (...) {
                    window.checkLoss();
                    throw;
                }
            }
        }
        runBlits(*trailing);
    }];
}
@end
