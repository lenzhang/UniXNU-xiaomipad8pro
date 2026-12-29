/* SPDX-License-Identifier: MIT */

// Tile functions. dispatchThreadsPerTile: runs one threadgroup per tile over the pixels the pass has drawn. This GPU has no
// programmable tile memory, so the replay ends the pass there: it stores every attachment, a kernel works on copies of the
// ones the function reaches (the translator loads a tile's pixels into its threadgroup's imageblock and stores them back),
// the copies go back, and the pass goes on by loading what it stored. The kernel and the copies join the render queue's job.
//
// Implemented: the implicit imageblock, and an explicit layout aliased onto it, of single-sampled color attachments. Refused by
// name: memoryless attachments, layered and multisampled passes, an imageblock or threadgroup memory that persists between the
// draws and dispatches of a pass (imageblockSampleLength, threadgroupMemoryLength), and dispatches of a region. While these are
// missing, supportsTileShaders and supportsImageBlocks answer NO.

@implementation NAMDirectTilePipeline
- (NSUInteger)maxTotalThreadsPerThreadgroup { return kernel.maxTotalThreadsPerThreadgroup; }
- (BOOL)threadgroupSizeMatchesTileSize { return tileSized; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)imageblockSampleLength
{
    NSUInteger bytes = 0;
    for (const auto color : colors)
        if (const auto format = directFormat(color))
            bytes += tex::format_info(format->texture).bytes;
    return bytes;
}
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)size
{
    return self.imageblockSampleLength * size.width * size.height;
}
@end

struct DirectTileState {
    using Bind = void (^)(id<MTLComputeCommandEncoder>);
    // What a binding call set, by argument kind and index: a buffer's offset may be set after it.
    enum Kind { Buffer, Offset, Texture, Sampler };
    NAMDirectTilePipeline* pipeline = nil;
    std::map<std::pair<Kind, NSUInteger>, Bind> bindings;
    std::vector<Bind> resources;
    std::array<NAMDirectTexture*, 8> copies{};
    std::vector<std::unique_ptr<DirectAddedPasses>> work;   // one per dispatch, for the replay
};

static void directSetTilePipeline(__unsafe_unretained NAMDirectRenderEncoder* encoder, NAMDirectRenderPipeline* pipeline)
{
    if (!encoder->tile)
        encoder->tile = std::make_shared<DirectTileState>();
    encoder->tile->pipeline = (NAMDirectTilePipeline*)pipeline;
}

static void directTileResource(__unsafe_unretained NAMDirectRenderEncoder* encoder, id resource, MTLResourceUsage usage, bool heap)
{
    if (!encoder->tile)
        encoder->tile = std::make_shared<DirectTileState>();
    encoder->tile->resources.push_back(^(id<MTLComputeCommandEncoder> compute) {
        if (heap)
            [compute useHeap:resource];
        else
            [compute useResource:resource usage:usage];
    });
}

// The integer format whose texels have the bits of `format`'s, which the translated function reads and writes.
static MTLPixelFormat directTileCopyFormat(MTLPixelFormat format)
{
    const auto direct = directFormat(format);
    if (!direct)
        return MTLPixelFormatInvalid;
    const auto& info = tex::format_info(direct->texture);
    switch (info.numeric) {
    case tex::Numeric::Uint:
    case tex::Numeric::Sint:
        return format;
    case tex::Numeric::Float:
        switch (format) {
        case MTLPixelFormatR16Float: return MTLPixelFormatR16Uint;
        case MTLPixelFormatRG16Float: return MTLPixelFormatRG16Uint;
        case MTLPixelFormatRGBA16Float: return MTLPixelFormatRGBA16Uint;
        case MTLPixelFormatR32Float: return MTLPixelFormatR32Uint;
        case MTLPixelFormatRG32Float: return MTLPixelFormatRG32Uint;
        case MTLPixelFormatRGBA32Float: return MTLPixelFormatRGBA32Uint;
        default: return MTLPixelFormatInvalid;
        }
    case tex::Numeric::Unorm:
    case tex::Numeric::Srgb:
    case tex::Numeric::Snorm:
        return info.blocked() ? MTLPixelFormatInvalid : info.bytes == 2 ? MTLPixelFormatR16Uint :
               info.bytes == 4 ? MTLPixelFormatR32Uint : info.bytes == 8 ? MTLPixelFormatRG32Uint : MTLPixelFormatInvalid;
    default:
        return MTLPixelFormatInvalid;
    }
}

// Ends the pass a replay has recorded so far. `encoder` goes on with its state and loads what the first part stored.
static void directSplitPass(piano_render_encoder* encoder)
{
    piano_render_encoder* raw = nullptr;
    checkedRender(piano_render_split(gDirectDeviceState->backend->render, encoder, &raw));
    PassHandle first(raw, piano_render_encoder_destroy);
    if (auto& uploads = directRenderRepackBatch->uploads; !uploads.empty()) {
        directQueueRender([&](render::DirectRenderEngine& device) { device.blit_pipelined(uploads, "linear-repack"); });
        uploads.clear();
    }
    directSubmitRenderPass(first.get(), DirectPassEnd::closed);
}

static void directReplayTile(const DirectTileEntry& entry, piano_render_encoder* encoder)
{
    directSplitPass(encoder);
    entry.work->run();
}

@implementation NAMDirectRenderEncoder (Tile)
- (DirectTileState&)tileState __attribute__((objc_direct))
{
    if (!tile)
        tile = std::make_shared<DirectTileState>();
    return *tile;
}
- (void)bindTile:(DirectTileState::Kind)kind index:(NSUInteger)index call:(DirectTileState::Bind)call __attribute__((objc_direct))
{
    if (self.ended) {
        [self fail:@"Direct render encoder already ended"];
        return;
    }
    auto& bindings = [self tileState].bindings;
    if (kind == DirectTileState::Buffer)
        bindings.erase({DirectTileState::Offset, index});
    bindings[{kind, index}] = call;
}
- (NSUInteger)tileWidth { return tileSize[0]; }
- (NSUInteger)tileHeight { return tileSize[1]; }
- (void)setTileBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    NSData* copy = bytes && length ? piano::a830::copy_mapped_data(bytes, length) : nil;
    [self bindTile:DirectTileState::Buffer index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setBytes:copy.bytes length:copy.length atIndex:index];
    }];
}
- (void)setTileBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    [self bindTile:DirectTileState::Buffer index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setBuffer:buffer offset:offset atIndex:index];
    }];
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    [self bindTile:DirectTileState::Offset index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setBufferOffset:offset atIndex:index];
    }];
}
- (void)setTileBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTileBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTileTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    // The slots above hold the attachments.
    if (index >= native::tile_texture) {
        [self fail:@"invalid Direct tile texture binding"];
        return;
    }
    [self bindTile:DirectTileState::Texture index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setTexture:texture atIndex:index];
    }];
}
- (void)setTileTextures:(const id<MTLTexture> __unsafe_unretained[])textures withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTileTexture:textures[i] atIndex:range.location + i];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    [self bindTile:DirectTileState::Sampler index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setSamplerState:sampler atIndex:index];
    }];
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])samplers withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTileSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)min lodMaxClamp:(float)max atIndex:(NSUInteger)index
{
    [self bindTile:DirectTileState::Sampler index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setSamplerState:sampler lodMinClamp:min lodMaxClamp:max atIndex:index];
    }];
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])samplers lodMinClamps:(const float[])mins
                lodMaxClamps:(const float[])maxs withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTileSamplerState:samplers[i] lodMinClamp:mins[i] lodMaxClamp:maxs[i] atIndex:range.location + i];
}
// The copy of attachment `color` that the kernel works on. The dispatches of a pass run one after the other and share it.
- (NAMDirectTexture*)tileCopy:(NSUInteger)color __attribute__((objc_direct))
{
    auto& copy = [self tileState].copies[color];
    if (copy)
        return copy;
    // A view of another format rules a compressed layout out, which the copy's integer view could not read.
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:targets[color].texture.pixelFormat
                                                                    width:renderArea[0] height:renderArea[1] mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
    copy = (NAMDirectTexture*)[self.device newTextureWithDescriptor:desc];
    if (!copy)
        throw std::runtime_error("Direct tile dispatch cannot allocate its attachment copy");
    return copy;
}
- (void)dispatchThreadsPerTile:(MTLSize)threads
{
    try {
        auto* arena = [self recordArena];
        if (!arena)
            return;
        auto& state = [self tileState];
        NAMDirectTilePipeline* pipeline = state.pipeline;
        if (!pipeline)
            throw std::invalid_argument("Direct tile dispatch has no tile pipeline");
        if (!threads.width || !threads.height || !threads.depth)
            return;
        if (threads.width > tileSize[0] || threads.height > tileSize[1] || threads.depth != 1)
            throw std::invalid_argument("Direct tile dispatch has more threads than the tile has pixels");
        if (renderLayers != 1)
            throw std::invalid_argument("unsupported Direct tile dispatch in a layered render pass");
        if (renderSamples != 1)
            throw std::invalid_argument("unsupported Direct tile dispatch in a multisampled render pass");
        const auto variant = [pipeline->kernel variant:nativeSize(threads) fullThreadgroups:true];
        std::array<bool, 8> used{};
        for (NSUInteger i = 0; i < used.size(); ++i) {
            used[i] = variant.uses_texture(native::tile_texture + unsigned(i));
            if (!used[i])
                continue;
            __unsafe_unretained NAMDirectTexture* texture = targets[i].texture;
            if (!texture || texture.pixelFormat != pipeline->colors[i])
                throw std::invalid_argument("Direct tile pipeline has another color format than the render pass");
            if (texture.storageMode == MTLStorageModeMemoryless || !texture->backing)
                throw std::invalid_argument("unsupported Direct tile dispatch over a memoryless attachment");
        }
        __unsafe_unretained NAMDirectCommandBuffer* commands = _commandBuffer;
        const auto size = MTLSizeMake(renderArea[0], renderArea[1], 1);
        const auto copyTargets = [&](bool back) {
            id<MTLBlitCommandEncoder> blit = nil;
            for (NSUInteger i = 0; i < used.size(); ++i) {
                if (!used[i])
                    continue;
                if (!blit)
                    blit = [commands blitCommandEncoder];
                const auto& target = targets[i];
                auto* copy = [self tileCopy:i];
                const auto origin = MTLOriginMake(0, 0, target.plane);
                if (back)
                    [blit copyFromTexture:copy sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size
                                toTexture:target.texture destinationSlice:target.slice destinationLevel:target.level
                        destinationOrigin:origin];
                else
                    [blit copyFromTexture:target.texture sourceSlice:target.slice sourceLevel:target.level sourceOrigin:origin
                               sourceSize:size toTexture:copy destinationSlice:0 destinationLevel:0
                        destinationOrigin:MTLOriginMake(0, 0, 0)];
            }
            [blit endEncoding];
        };
        auto work = std::make_unique<DirectAddedPasses>();
        @synchronized(commands) {
            *work = [commands addedPasses:[&] {
                [commands recordConversions:^{
                    copyTargets(false);
                    auto* compute = (NAMDirectComputeEncoder*)[commands computeCommandEncoder];
                    for (const auto& [slot, bind] : state.bindings)
                        bind(compute);
                    for (const auto& bind : state.resources)
                        bind(compute);
                    for (NSUInteger i = 0; i < used.size(); ++i) {
                        if (!used[i])
                            continue;
                        const auto format = directTileCopyFormat(pipeline->colors[i]);
                        id<MTLTexture> view = format == pipeline->colors[i] ? [self tileCopy:i] :
                            [[self tileCopy:i] newTextureViewWithPixelFormat:format];
                        if (!view)
                            throw std::runtime_error("unsupported Direct tile attachment format");
                        [compute setTexture:view atIndex:native::tile_texture + i];
                    }
                    [compute setComputePipelineState:pipeline->kernel];
                    [compute setImageblockWidth:tileSize[0] height:tileSize[1]];
                    [compute setRenderArea:renderArea];
                    [compute dispatchThreadgroups:MTLSizeMake((renderArea[0] + tileSize[0] - 1) / tileSize[0],
                                                              (renderArea[1] + tileSize[1] - 1) / tileSize[1], 1)
                            threadsPerThreadgroup:threads];
                    [compute endEncoding];
                    copyTargets(true);
                }];
                [commands flushCompute];
            }];
        }
        if (commands.error)
            return;
        auto* entry = arena->make<DirectTileEntry>();
        entry->work = state.work.emplace_back(std::move(work)).get();
        [self append:entry];
        readsAttachment = true;   // the pass before this one ends first
    } catch (const std::exception& error) {
        [self fail:@(error.what())
        accounting:piano::direct::FailureReason::command_buffer_failed
            detail:"op=dispatchThreadsPerTile"];
    }
}
- (void)dispatchThreadsPerTile:(MTLSize)threads inRegion:(MTLRegion)region
{
    (void)threads;
    (void)region;
    [self unsupported:_cmd];
}
@end
