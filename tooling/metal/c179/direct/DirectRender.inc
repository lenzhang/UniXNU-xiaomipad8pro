/* SPDX-License-Identifier: MIT */

@interface NAMDirectRenderPipeline : NAMDirectObject <MTLRenderPipelineState> {
@public
    std::shared_ptr<piano_render_pipeline> pipeline;
}
@end
@implementation NAMDirectRenderPipeline
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
@end

@interface NAMDirectDepthStencil : NAMDirectObject <MTLDepthStencilState> {
@public
    piano_render_depth_stencil nativeState;
}
@end
@implementation NAMDirectDepthStencil
@end

static piano_render_shader shader(id<MTLFunction> function, MTLFunctionType type, id<MTLDevice> device)
{
    verifyObject((NAMDirectObject*)function, [NAMDirectFunction class], device);
    if (!function || function.functionType != type)
        throw std::invalid_argument("missing Direct render shader");
    auto* fn = (NAMDirectFunction*)function;
    // A specialized function (newFunctionWithDescriptor: with a specializedName, as Core Animation makes all of its
    // shaders) keeps its library entry in entryName; name is the caller's label for the specialization.
    return {fn.libraryBytes.bytes, fn.libraryBytes.length, (fn.entryName ?: fn.name).UTF8String, nullptr, 0};
}

static id<MTLRenderPipelineState> makeRenderPipeline(id<MTLDevice> device, MTLRenderPipelineDescriptor* desc)
{
    if (!desc || desc.supportIndirectCommandBuffers ||
        desc.maxVertexAmplificationCount > 1 || desc.rasterizationEnabled == NO ||
        desc.vertexLinkedFunctions.functions.count || desc.fragmentLinkedFunctions.functions.count ||
        desc.vertexPreloadedLibraries.count || desc.fragmentPreloadedLibraries.count)
        throw std::invalid_argument("unsupported Direct render pipeline features");

    piano_render_pipeline_desc p;
    piano_render_pipeline_defaults(&p);
    p.vertex = shader(desc.vertexFunction, MTLFunctionTypeVertex, device);
    p.fragment = shader(desc.fragmentFunction, MTLFunctionTypeFragment, device);
    const auto vertexConstants = renderConstants((NAMDirectFunction*)desc.vertexFunction);
    const auto fragmentConstants = renderConstants((NAMDirectFunction*)desc.fragmentFunction);
    p.vertex.constants = vertexConstants.data();
    p.vertex.constant_count = vertexConstants.size();
    p.fragment.constants = fragmentConstants.data();
    p.fragment.constant_count = fragmentConstants.size();
    p.samples = u32(desc.rasterSampleCount);
    p.depth_format = directPipelineDepthFormat(desc);
    p.alpha_to_coverage = desc.alphaToCoverageEnabled;
    p.alpha_to_one = desc.alphaToOneEnabled;
    for (NSUInteger i = 0; i < std::size(p.blend); ++i) {
        auto* color = desc.colorAttachments[i];
        const auto mask = color.writeMask;
        // Gen8 components are RGBA in ascending bit order. Metal is descending.
        const uint8_t nativeMask = ((mask & 8) >> 3) | ((mask & 4) >> 1) | ((mask & 2) << 1) | ((mask & 1) << 3);
        p.color_formats[i] = u32(color.pixelFormat);
        p.blend[i] = {uint8_t(color.blendingEnabled), nativeMask,
                      u8(color.rgbBlendOperation), u8(color.alphaBlendOperation),
                      u8(color.sourceRGBBlendFactor), u8(color.destinationRGBBlendFactor),
                      u8(color.sourceAlphaBlendFactor), u8(color.destinationAlphaBlendFactor)};
    }
    for (NSUInteger i = 0; desc.vertexDescriptor && i < std::size(p.layouts); ++i) {
        auto* attribute = desc.vertexDescriptor.attributes[i];
        auto* layout = desc.vertexDescriptor.layouts[i];
        p.attributes[i] = {u32(attribute.format), u32(attribute.offset), u32(attribute.bufferIndex)};
        p.layouts[i] = {u32(layout.stride), u32(layout.stepFunction), u32(layout.stepRate)};
    }
    auto* state = [NAMDirectRenderPipeline new];
    state.device = device;
    state.label = desc.label;
    piano_render_pipeline* pipeline = nullptr;
    checkedRender(piano_render_pipeline_create_with_stencil(
        gDirectDeviceState->backend->render, &p, u32(desc.stencilAttachmentPixelFormat), &pipeline));
    state->pipeline.reset(pipeline, piano_render_pipeline_destroy);
    return state;
}

static uint32_t unorm(double value, unsigned bits)
{
    if (std::isnan(value))
        value = 0;
    return uint32_t(std::round(std::clamp(value, 0., 1.) * ((UINT64_C(1) << bits) - 1)));
}

static uint16_t halfBits(double value)
{
    const _Float16 half = value;
    return std::bit_cast<uint16_t>(half);
}

static void colorClear(piano_render_attachment& attachment, MTLClearColor color)
{
    auto* words = attachment.clear;
    const auto format = MTLPixelFormat(attachment.format);
    if (format == MTLPixelFormatRGBA8Unorm_sRGB || format == MTLPixelFormatBGRA8Unorm_sRGB) {
        auto srgb = [](double x) { return x <= .0031308 ? 12.92 * x : 1.055 * std::pow(x, 1. / 2.4) - .055; };
        color.red = srgb(color.red);
        color.green = srgb(color.green);
        color.blue = srgb(color.blue);
    }
    switch (format) {
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
        words[0] = unorm(color.red, 8) | (unorm(color.green, 8) << 8) |
                   (unorm(color.blue, 8) << 16) | (unorm(color.alpha, 8) << 24);
        break;
    case MTLPixelFormatBGR10A2Unorm:
        words[0] = unorm(color.red, 10) | (unorm(color.green, 10) << 10) |
                   (unorm(color.blue, 10) << 20) | (unorm(color.alpha, 2) << 30);
        break;
    case MTLPixelFormatR16Float:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatRGBA16Float:
        words[0] = halfBits(color.red) | (uint32_t(halfBits(color.green)) << 16);
        words[1] = halfBits(color.blue) | (uint32_t(halfBits(color.alpha)) << 16);
        break;
    case MTLPixelFormatR32Float:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA32Float:
        words[0] = std::bit_cast<uint32_t>(float(color.red));
        words[1] = std::bit_cast<uint32_t>(float(color.green));
        words[2] = std::bit_cast<uint32_t>(float(color.blue));
        words[3] = std::bit_cast<uint32_t>(float(color.alpha));
        break;
    default:
        throw std::invalid_argument("unsupported Direct color clear format");
    }
}

static PassHandle makeRenderPass(NAMDirectCommandBuffer* commands, MTLRenderPassDescriptor* descriptor)
{
    auto device = commands.device;
    if (!descriptor || descriptor.visibilityResultBuffer || descriptor.rasterizationRateMap ||
        descriptor.imageblockSampleLength || descriptor.threadgroupMemoryLength)
        throw std::invalid_argument("unsupported Direct render pass features");

    piano_render_pass_desc pass;
    piano_render_pass_defaults(&pass);
    pass.layers = u32(std::max(NSUInteger(1), descriptor.renderTargetArrayLength));
    pass.width = u32(descriptor.renderTargetWidth);
    pass.height = u32(descriptor.renderTargetHeight);
    bool haveAttachment = false;
    auto setAttachment = [&](piano_render_attachment& output, MTLRenderPassAttachmentDescriptor* input) {
        auto* texture = (NAMDirectTexture*)input.texture;
        if (!texture)
            return;
        verifyObject(texture, [NAMDirectTexture class], device);
        if (input.depthPlane || input.resolveDepthPlane || input.level >= texture.mipmapLevelCount ||
            input.slice >= texture.arrayLength || pass.layers > texture.arrayLength - input.slice)
            throw std::invalid_argument("Direct render attachment subresource is out of bounds");
        const auto& mip = texture->layout->mips()[texture.rootBaseLevel + input.level];
        if (descriptor.renderTargetWidth > mip.width || descriptor.renderTargetHeight > mip.height)
            throw std::invalid_argument("Direct render area exceeds the attachment");
        if (haveAttachment && pass.samples != texture.sampleCount)
            throw std::invalid_argument("Direct render attachments have differing sample counts");
        haveAttachment = true;
        pass.width = pass.width ? std::min(pass.width, mip.width) : mip.width;
        pass.height = pass.height ? std::min(pass.height, mip.height) : mip.height;
        pass.samples = u32(texture.sampleCount);
        output.format = u32(texture.pixelFormat);
        output.load = u32(input.loadAction);
        output.store = u32(input.storeAction);
        output.backing = [texture renderSurface:input.level slice:input.slice];
        if (texture->backing)
            [commands trackRange:[texture directRange].region(output.backing.memory.offset, mip.slice_bytes, pass.layers)
                           write:true];
        if (input.resolveTexture) {
            auto* resolve = (NAMDirectTexture*)input.resolveTexture;
            verifyObject(resolve, [NAMDirectTexture class], device);
            if (resolve.pixelFormat != texture.pixelFormat || resolve.sampleCount != 1 ||
                input.resolveSlice >= resolve.arrayLength || pass.layers > resolve.arrayLength - input.resolveSlice ||
                input.resolveLevel >= resolve.mipmapLevelCount)
                throw std::invalid_argument("invalid Direct resolve attachment");
            const auto& resolvedMip = resolve->layout->mips()[resolve.rootBaseLevel + input.resolveLevel];
            if (resolvedMip.width < pass.width || resolvedMip.height < pass.height)
                throw std::invalid_argument("Direct resolve attachment is smaller than the render area");
            output.resolve = [resolve renderSurface:input.resolveLevel slice:input.resolveSlice];
            [commands trackRange:[resolve directRange].region(output.resolve.memory.offset, resolvedMip.slice_bytes, pass.layers)
                           write:true];
        }
    };
    for (NSUInteger i = 0; i < std::size(pass.colors); ++i) {
        auto* color = descriptor.colorAttachments[i];
        setAttachment(pass.colors[i], color);
        if (pass.colors[i].format && color.loadAction == MTLLoadActionClear)
            colorClear(pass.colors[i], color.clearColor);
    }
    setAttachment(pass.depth, descriptor.depthAttachment);
    setAttachment(pass.stencil, descriptor.stencilAttachment);
    const auto stencilFormat = pass.stencil.format;
    switch (stencilFormat) {
    case MTLPixelFormatInvalid:
    case MTLPixelFormatStencil8:
    case MTLPixelFormatDepth32Float_Stencil8:
    case MTLPixelFormatX32_Stencil8:
    case MTLPixelFormatDepth24Unorm_Stencil8:
        break;
    default:
        throw std::invalid_argument("Direct stencil attachment requires a stencil plane");
    }
    directDepthStencilAttachments(pass, descriptor);
    // Preserve the Metal attachment format after selecting its storage plane.
    pass.stencil.format = stencilFormat;
    piano_render_encoder* encoder = nullptr;
    checkedRender(piano_render_begin(&pass, &encoder));
    return PassHandle(encoder, piano_render_encoder_destroy);
}

@interface NAMDirectRenderEncoder : NAMDirectEncoder <MTLRenderCommandEncoder> {
@public
    std::shared_ptr<piano_render_encoder> pass;
}
@end

@implementation NAMDirectRenderEncoder {
    NSMutableArray<void (^)(piano_render_encoder*)>* _operations;
    std::array<std::array<NAMDirectBuffer*, native::buffer_slots>, 2> _buffers;
    piano_render_rasterizer _rasterizer;
}
- (void)record:(void (^)(piano_render_encoder*))operation
{
    if (self.ended) {
        [self fail:@"Direct render encoder already ended"];
        return;
    }
    if (!_operations)
        _operations = [NSMutableArray array];
    [_operations addObject:[operation copy]];
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline
{
    if (![pipeline isKindOfClass:[NAMDirectRenderPipeline class]] || pipeline.device != self.device) {
        [self fail:@"foreign Direct render pipeline"];
        return;
    }
    auto* state = (NAMDirectRenderPipeline*)pipeline;
    [self record:^(piano_render_encoder* encoder) { checkedRender(piano_render_set_pipeline(encoder, state->pipeline.get())); }];
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(unsigned)stage
{
    if (index >= native::buffer_slots || (buffer && (![buffer isKindOfClass:[NAMDirectBuffer class]] || buffer.device != self.device))) {
        [self fail:@"invalid Direct graphics buffer binding"];
        return;
    }
    auto* owned = (NAMDirectBuffer*)buffer;
    _buffers[stage][index] = owned;
    // Graphics shader write masks are only resolved on the worker.
    if (owned && offset < owned.length)
        [self.commandBuffer trackRange:[owned directRange].region(offset, owned.length - offset) write:true];
    [self record:^(piano_render_encoder* encoder) {
        const auto view = owned ? [owned viewAt:offset length:0] : render::BufferView{};
        checkedRender(piano_render_set_buffer(encoder, stage, uint32_t(index),
            {owned ? owned->backing.get() : nullptr, view.offset, view.length}));
    }];
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self setBuffer:b offset:o index:i stage:0]; }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self setBuffer:b offset:o index:i stage:1]; }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets
             range:(NSRange)range stage:(unsigned)stage
{
    if (range.location > native::buffer_slots || range.length > native::buffer_slots - range.location) {
        [self fail:@"invalid Direct graphics buffer range"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers[i] offset:offsets[i] index:range.location + i stage:stage];
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range
{
    [self setBuffers:buffers offsets:offsets range:range stage:0];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range
{
    [self setBuffers:buffers offsets:offsets range:range stage:1];
}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i
{
    if (i < native::buffer_slots) [self setVertexBuffer:_buffers[0][i] offset:o atIndex:i];
    else [self fail:@"invalid Direct graphics buffer slot"];
}
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i
{
    if (i < native::buffer_slots) [self setFragmentBuffer:_buffers[1][i] offset:o atIndex:i];
    else [self fail:@"invalid Direct graphics buffer slot"];
}
- (void)setBytes:(const void*)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(unsigned)stage
{
    if (!length) {
        [self setBuffer:nil offset:0 index:index stage:stage];
        return;
    }
    id<MTLBuffer> buffer = bytes ? [self.device newBufferWithBytes:bytes length:length options:MTLResourceStorageModeShared] : nil;
    if (buffer) [self setBuffer:buffer offset:0 index:index stage:stage];
    else [self fail:@"cannot allocate Direct graphics inline bytes"];
}
- (void)setVertexBytes:(const void*)b length:(NSUInteger)n atIndex:(NSUInteger)i { [self setBytes:b length:n index:i stage:0]; }
- (void)setFragmentBytes:(const void*)b length:(NSUInteger)n atIndex:(NSUInteger)i { [self setBytes:b length:n index:i stage:1]; }
- (void)setTexture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(unsigned)stage
{
    if (texture && (![texture isKindOfClass:[NAMDirectTexture class]] || texture.device != self.device)) {
        [self fail:@"foreign Direct graphics texture"];
        return;
    }
    auto* owned = (NAMDirectTexture*)texture;
    if (owned)
        [self.commandBuffer trackRange:[owned directRange] write:false];
    [self record:^(piano_render_encoder* encoder) {
        piano_render_texture_desc desc{};
        if (owned) {
            if (!owned->backing)
                throw std::invalid_argument("Direct sampled texture has no backing");
            const auto& spec = owned->layout->spec();
            desc = {{owned->backing.get(), 0, 0}, u32(owned.pixelFormat), spec.width, spec.height, spec.mip_levels,
                    spec.layers, spec.samples, uint32_t(spec.mode)};
            desc.base_mip = u32(owned.rootBaseLevel);
            desc.base_layer = u32(owned.rootBaseSlice);
            desc.mip_count = u32(owned.mipmapLevelCount);
            desc.layer_count = u32(owned.arrayLength);
            if (spec.linear_import) {
                desc.row_pitch = spec.linear_import->row_pitch;
                desc.plane_offset = spec.linear_import->offset;
            }
        }
        checkedRender(piano_render_set_texture(encoder, stage, u32(index), owned ? &desc : nullptr));
    }];
}
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self setTexture:t index:i stage:0]; }
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self setTexture:t index:i stage:1]; }
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained[])textures range:(NSRange)range stage:(unsigned)stage
{
    if (range.location > native::texture_slots || range.length > native::texture_slots - range.location) {
        [self fail:@"invalid Direct graphics texture range"];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTexture:textures[i] index:range.location + i stage:stage];
}
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained[])textures withRange:(NSRange)range
{
    [self setTextures:textures range:range stage:0];
}
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained[])textures withRange:(NSRange)range
{
    [self setTextures:textures range:range stage:1];
}
- (void)setSampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(unsigned)stage
{
    if (sampler && (![sampler isKindOfClass:[NAMDirectSampler class]] || sampler.device != self.device)) {
        [self fail:@"foreign Direct graphics sampler"];
        return;
    }
    auto* descriptor = ((NAMDirectSampler*)sampler).descriptor;
    [self record:^(piano_render_encoder* encoder) {
        piano_render_sampler_desc state{};
        if (descriptor)
            state = samplerState(descriptor, descriptor.lodMinClamp, descriptor.lodMaxClamp);
        checkedRender(piano_render_set_sampler(encoder, stage, u32(index), descriptor ? &state : nullptr));
    }];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self setSampler:s index:i stage:0]; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self setSampler:s index:i stage:1]; }
- (void)setFragmentTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)textureIndex
              samplerState:(id<MTLSamplerState>)sampler atSamplerIndex:(NSUInteger)samplerIndex
{
    [self setFragmentTexture:texture atIndex:textureIndex];
    [self setFragmentSamplerState:sampler atIndex:samplerIndex];
}
- (void)setLineWidth:(float)width
{
    if (width == 1.0f)
        return;
    [self unsupported:_cmd];
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
    (void)offset;
    if (mode == MTLVisibilityResultModeDisabled)
        return;
    [self unsupported:_cmd];
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage
{
    if (resource && resource.device != self.device)
        [self fail:@"foreign Direct render resource"];
    else if (resource)
        [self.commandBuffer retainResource:resource usage:usage];
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages
{
    (void)stages;
    [self recordUpdateFence:fence];
}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages
{
    (void)stages;
    [self recordWaitForFence:fence];
}
- (NSUInteger)tileWidth
{
    directUnsupportedOnce(_cmd);
    return 0;
}
- (NSUInteger)tileHeight
{
    directUnsupportedOnce(_cmd);
    return 0;
}
- (void)setTileBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    (void)buffer;
    (void)offset;
    (void)index;
    [self unsupported:_cmd];
}
- (void)setTileBytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    (void)bytes;
    (void)length;
    (void)index;
    [self unsupported:_cmd];
}
- (void)setTileTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    (void)texture;
    (void)index;
    [self unsupported:_cmd];
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile
{
    (void)threadsPerTile;
    [self unsupported:_cmd];
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile inRegion:(MTLRegion)region
{
    (void)threadsPerTile;
    (void)region;
    [self unsupported:_cmd];
}
- (void)setViewport:(MTLViewport)view
{
    [self record:^(piano_render_encoder* e) {
        checkedRender(piano_render_set_viewport(e, view.originX, view.originY, view.width, view.height, view.znear, view.zfar));
    }];
}
- (void)setScissorRect:(MTLScissorRect)rect
{
    [self record:^(piano_render_encoder* e) {
        if (rect.x > INT32_MAX || rect.y > INT32_MAX || rect.width > INT32_MAX || rect.height > INT32_MAX)
            throw std::out_of_range("Direct scissor exceeds signed 32-bit coordinates");
        checkedRender(piano_render_set_scissor(e, int32_t(rect.x), int32_t(rect.y), int32_t(rect.width), int32_t(rect.height)));
    }];
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
    [self record:^(piano_render_encoder* e) { checkedRender(piano_render_set_blend_color(e, r, g, b, a)); }];
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
    [self record:^(piano_render_encoder* e) { checkedRender(piano_render_set_stencil_reference(e, uint8_t(front), uint8_t(back))); }];
}
- (void)setStencilReferenceValue:(uint32_t)value { [self setStencilFrontReferenceValue:value backReferenceValue:value]; }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state
{
    if (state && (![state isKindOfClass:[NAMDirectDepthStencil class]] || state.device != self.device)) {
        [self fail:@"foreign Direct depth state"];
        return;
    }
    const auto depth = state ? ((NAMDirectDepthStencil*)state)->nativeState : directDepthStencilState(nil);
    [self record:^(piano_render_encoder* e) {
        checkedRender(piano_render_set_depth_stencil(e, &depth));
    }];
}
- (void)rasterizerChanged
{
    const auto state = _rasterizer;
    [self record:^(piano_render_encoder* e) { checkedRender(piano_render_set_rasterizer(e, &state)); }];
}
- (void)setCullMode:(MTLCullMode)mode { _rasterizer.cull_mode = uint8_t(mode); [self rasterizerChanged]; }
- (void)setFrontFacingWinding:(MTLWinding)winding { _rasterizer.winding = uint8_t(winding); [self rasterizerChanged]; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode { _rasterizer.triangle_fill_mode = uint8_t(mode); [self rasterizerChanged]; }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { _rasterizer.depth_clip_mode = uint8_t(mode); [self rasterizerChanged]; }
- (void)setDepthBias:(float)bias slopeScale:(float)scale clamp:(float)clamp
{
    _rasterizer.depth_bias = bias;
    _rasterizer.slope_scale = scale;
    _rasterizer.clamp = clamp;
    [self rasterizerChanged];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
        instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base
{
    [self record:^(piano_render_encoder* e) {
        if (!count || !instances)
            return;
        const piano_render_draw_desc draw{.primitive = u32(primitive), .count = u32(count), .instances = u32(instances),
                                           .base_vertex = u32(start), .base_instance = u32(base)};
        checkedRender(piano_render_draw(e, &draw));
    }];
}
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i
{
    [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:i baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n
{
    [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)type
                  indexBuffer:(id<MTLBuffer>)indices indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
                    baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance
{
    if (count && instances && [indices isKindOfClass:NAMDirectBuffer.class]) {
        const size_t element = type == MTLIndexTypeUInt16 ? 2 : 4;
        if (offset <= indices.length && count <= (indices.length - offset) / element)
            [self.commandBuffer trackRange:[(NAMDirectBuffer*)indices directRange].region(offset, count * element) write:false];
    }
    [self record:^(piano_render_encoder* e) {
        if (!count || !instances)
            return;
        verifyObject((NAMDirectObject*)indices, [NAMDirectBuffer class], self.device);
        auto* source = (NAMDirectBuffer*)indices;
        if (!source || baseVertex < 0 || (type != MTLIndexTypeUInt16 && type != MTLIndexTypeUInt32))
            throw std::invalid_argument("unsupported Direct indexed draw");
        const size_t element = type == MTLIndexTypeUInt16 ? 2 : 4;
        if (offset % element || offset > source.length || count > (source.length - offset) / element)
            throw std::out_of_range("Direct indexed draw exceeds its index buffer");
        // Validate the same bytes the GPU will read, after earlier encoders retire.
        auto snapshot = allocateMetal(count * element);
        auto* bytes = static_cast<std::byte*>(piano_render_buffer_contents(snapshot.get()));
        const auto view = [source viewAt:offset length:count * element];
        std::memcpy(bytes, view.buffer.contents().data() + view.offset, view.length);
        uint32_t max = 0;
        for (size_t i = 0; i < count; ++i) {
            uint32_t index = 0;
            std::memcpy(&index, bytes + i * element, element);
            max = std::max(index, max);
        }
        const piano_render_draw_desc draw{.primitive = u32(primitive),
            .index_type = type == MTLIndexTypeUInt16 ? PIANO_RENDER_INDEX_UINT16 : PIANO_RENDER_INDEX_UINT32,
            .count = u32(count), .instances = u32(instances), .base_vertex = u32(baseVertex),
            .base_instance = u32(baseInstance), .max_index = max, .indices = {snapshot.get(), 0, 0}};
        checkedRender(piano_render_draw(e, &draw));
    }];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t
                  indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i
{
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o instanceCount:i baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t
                  indexBuffer:(id<MTLBuffer>)b indexBufferOffset:(NSUInteger)o
{
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)endEncoding
{
    if (![self finish])
        return;
    auto encoder = std::move(pass);
    auto* operations = _operations;
    _operations = nil;
    [self.commandBuffer endEncoder:^{
        for (void (^operation)(piano_render_encoder*) in operations)
            operation(encoder.get());
        auto* engine = gDirectDeviceState->backend->render;
        piano_render_commands* raw = nullptr;
        checkedRender(piano_render_end(engine, encoder.get(), &raw));
        DrawList commands(raw, piano_render_commands_destroy);
        const auto status = piano_render_submit(engine, commands.get(), nullptr, nullptr);
        if (status != PIANO_RENDER_OK) {
            if (status == PIANO_RENDER_TIMEOUT)
                gDirectDeviceState->renderFence.timeout();
            if (render::unwrap(engine).lost())
                directLoseDevice();
            checkedRender(status);
        }
    }];
}
@end
