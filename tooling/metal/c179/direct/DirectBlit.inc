/* SPDX-License-Identifier: MIT */

struct DirectTextureRegion {
    render::BufferView buffer;
    uint32_t pitch;
    uint32_t rowBytes;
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
    return {{render::unwrap(texture->backing.get()), offset, 0}, surface.row_pitch, u32(size.width * pixel)};
}

@interface NAMDirectBlitEncoder : NAMDirectEncoder <MTLBlitCommandEncoder>
@end

@implementation NAMDirectBlitEncoder {
    std::vector<render::Blit> _operations;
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
- (void)synchronizeResource:(id<MTLResource>)resource
{
    // Every preceding encoder is retired and imported writes are invalidated.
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
    auto operations = std::make_shared<std::vector<render::Blit>>(std::move(_operations));
    auto* device = (NAMDirectDevice*)self.device;
    [self.commandBuffer endEncoder:^{
        auto& engine = render::unwrap(device->backend->render);
        try {
            for (const auto& operation : *operations)
                engine.blit(operation);
        } catch (...) {
            device->lost = engine.lost();
            throw;
        }
    }];
}
@end
