/* SPDX-License-Identifier: MIT */
// MTLParallelRenderCommandEncoder: one render pass whose draws several threads record. It draws in the order its
// encoders were made, not in the order they were filled or ended.
//
// The pass is an ordinary render encoder, which holds the attachments, the clears and the store actions. Each encoder
// made from it is a render encoder without a pass of its own that records into its own arena; what it tells the command
// buffer (accesses, references, fences) already takes the command buffer's lock. endEncoding hands the entries over.
@interface NAMDirectPartEncoder : NAMDirectRenderEncoder
@end

@implementation NAMDirectRenderEncoder (DirectParallel)
// Everything a part recorded, behind what the pass has.
- (void)take:(NAMDirectRenderEncoder*)part
{
    // A pass declares its argument resources once, for all of its draws: its first entry, which `part` has too.
    if (NSArray<NSMutableSet*>* declared = objc_getAssociatedObject(part, &directStageResources)) {
        NSArray<NSMutableSet*>* ours = directDeclaredResources(self);
        for (unsigned stage = 0; stage < 2; ++stage)
            [ours[stage] unionSet:declared[stage]];
    }
    for (unsigned stage = 0; stage < 2; ++stage)
        _looksUpTextures[stage] = _looksUpTextures[stage] || part->_looksUpTextures[stage];
    readsAttachment = readsAttachment || part->readsAttachment;
    _diagnosed = _diagnosed || part->_diagnosed;
    _executes = _executes || part->_executes;
    _recordedDraws += part->_recordedDraws;
    _recordedIndexBytes += part->_recordedIndexBytes;
    _entries += part->_entries - 1;
    std::ranges::move(part->_conversions, std::back_inserter(_conversions));
    if (auto* first = part->_first->next) {
        _last->next = first;
        _last = part->_last;
    }
    part->_first = part->_last = part->_resources = nullptr;
    _arena->make<std::shared_ptr<piano::direct::DirectCommandArena>>(std::move(part->_arena));
}
// The stream before a part is another encoder's: its defaults are recorded like other values.
- (void)startPart
{
    _state.continues = true;
    _visibilityMode = UINT32_MAX;
}
- (void)endPart
{
    if (_ended)
        [self fail:@"Direct encoder already ended"];
    _ended = YES;
}
@end

@implementation NAMDirectPartEncoder
- (void)endEncoding { [self endPart]; }
@end

@interface NAMDirectParallelRenderEncoder : NAMDirectObject <MTLParallelRenderCommandEncoder>
@end

@implementation NAMDirectParallelRenderEncoder {
@public
    NAMDirectRenderEncoder* _pass;
    NSMutableArray<NAMDirectPartEncoder*>* _parts;
    NSUInteger _width, _height;   // the pass's: a render encoder's first viewport and scissor rectangle
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoder
{
    auto* part = [NAMDirectPartEncoder new];
    part->_device = _device;
    part->_arena = std::make_shared<piano::direct::DirectCommandArena>();
    part->visibilityBuffer = _pass->visibilityBuffer;
    part->visibilityAccumulate = _pass->visibilityAccumulate;
    part->attachmentRanges = _pass->attachmentRanges;
    @synchronized(self) {
        if (_pass->_ended) {
            [_pass fail:@"Direct parallel render encoder already ended"];
            return nil;
        }
        part.commandBuffer = _pass->_commandBuffer;
        [_parts addObject:part];
    }
    [part recordArgumentResources];
    // An encoder starts with Metal's defaults, whatever the one before it left in the pass.
    [part startPart];
    [part setViewport:{0, 0, double(_width), double(_height), 0, 1}];
    [part setScissorRect:{0, 0, _width, _height}];
    [part setDepthStencilState:nil];
    [part setStencilReferenceValue:0];
    [part setBlendColorRed:0 green:0 blue:0 alpha:0];
    [part setCullMode:MTLCullModeNone];
    [part setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    return part;
}
- (void)endEncoding
{
    @synchronized(self) {
        for (NAMDirectPartEncoder* part in _parts) {
            if (!part->_ended)
                [_pass fail:@"a parallel render encoder ended before one of its encoders"];
            if (part->_arena && !_pass->_ended)
                [_pass take:part];
        }
        _parts = nil;
        [_pass endEncoding];
    }
}
- (void)setLabel:(NSString*)label
{
    [super setLabel:label];
    [_pass setLabel:label];
}
- (id<MTLCommandBuffer>)commandBuffer { return _pass->_commandBuffer; }
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index { [_pass setColorStoreAction:action atIndex:index]; }
- (void)setDepthStoreAction:(MTLStoreAction)action { [_pass setDepthStoreAction:action]; }
- (void)setStencilStoreAction:(MTLStoreAction)action { [_pass setStencilStoreAction:action]; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index
{
    [_pass setColorStoreActionOptions:options atIndex:index];
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { [_pass setDepthStoreActionOptions:options]; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { [_pass setStencilStoreActionOptions:options]; }
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before API_AVAILABLE(macos(26.0))
{
    [_pass barrierAfterQueueStages:after beforeStages:before];
}
- (void)insertDebugSignpost:(NSString*)label { [_pass insertDebugSignpost:label]; }
- (void)pushDebugGroup:(NSString*)label { [_pass pushDebugGroup:label]; }
- (void)popDebugGroup { [_pass popDebugGroup]; }
@end

@implementation NAMDirectCommandBuffer (DirectParallel)
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor*)descriptor
{
    auto* pass = (NAMDirectRenderEncoder*)[self renderCommandEncoderWithDescriptor:descriptor];
    if (!pass)
        return nil;
    auto* encoder = [NAMDirectParallelRenderEncoder new];
    encoder->_device = _device;
    encoder->_pass = pass;
    encoder->_parts = [NSMutableArray array];
    NSUInteger width = descriptor.renderTargetWidth ?: NSUIntegerMax, height = descriptor.renderTargetHeight ?: NSUIntegerMax;
    const auto fit = [&](MTLRenderPassAttachmentDescriptor* attachment) {
        if (id<MTLTexture> texture = attachment.texture) {
            width = std::min(width, std::max<NSUInteger>(texture.width >> attachment.level, 1));
            height = std::min(height, std::max<NSUInteger>(texture.height >> attachment.level, 1));
        }
    };
    for (NSUInteger i = 0; i < 8; ++i)
        fit(descriptor.colorAttachments[i]);
    fit(descriptor.depthAttachment);
    fit(descriptor.stencilAttachment);
    encoder->_width = width;
    encoder->_height = height;
    return encoder;
}
@end
