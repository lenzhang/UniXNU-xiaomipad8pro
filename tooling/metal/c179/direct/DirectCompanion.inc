/* SPDX-License-Identifier: MIT */

// Video (MTL 500-510, 520-530, 540-545, 550, 551, 562) and extended-range (552-555) textures keep YCbCr, split
// planes or biased codes in memory, which the render backend cannot blend and the texture unit mostly cannot
// return; PVRTC blocks (160-167) no Adreno decodes. Such a texture has a companion image, of 16 bits per channel
// (8 for PVRTC, which is only sampled). A draw, a pass or a kernel that needs the
// texture uses the companion; ordinary render passes (video_codec.metal) in the same command buffer decode the
// memory into it before that encoder and encode it back after an encoder that wrote it. Nothing waits on the CPU.
// Sampling an XR texture in a draw needs no companion. A YCbCr one always takes it, 8-bit 4:2:0 too: Apple's texture unit
// converts every texel to RGB, chroma interpolated at its centre, and then filters; the two-plane fetch of the A830 filters
// luma and chroma first, and its texel fetch does not interpolate chroma at all.
// A shader-writable A8 plane in a buffer that ends at its last texel has one too (directTightPlane); copies of its
// rows, in the same places, keep the two equal.

#include "kernels/video_codec.hpp"

static NAMDirectBuffer* importSurface(id<MTLDevice> device, IOSurfaceRef surface, const char*& error);

// The range Apple's GPUs keep an extended-range colour in (gfx/air.h): MTL 555 alone blends in another range than
// it stores.
static uint8_t directExtendedRange(const tex::VideoCodec& codec)
{
    if (!(codec.flags & PIANO_VIDEO_SRGB))
        return GFX_RANGE_ENCODED;
    return codec.alpha ? GFX_RANGE_LINEAR : GFX_RANGE_SPLIT;
}

// The codec of a texture whose memory holds the coded texels. A memoryless or a multisample XR texture is
// stored as the companion's format to begin with (directAttachmentStorage) and has none.
static std::optional<tex::VideoCodec> directCodec(NAMDirectTexture* texture)
{
    return texture && texture->layout ? tex::video_codec(texture->layout->spec().format) : std::nullopt;
}

// A coded texture whose texels no shader reads in place.
static bool directTightPlane(NAMDirectTexture* texture);
static bool directReadsCompanion(NAMDirectTexture* texture)
{
    if (directTightPlane(texture))
        return true;
    return directCodec(texture) && tex::format_info(texture->layout->spec().format).numeric != tex::Numeric::XR;
}

// Argument buffers may take the ID of a heap's coded texture after the encoder that declared the heap has ended, too
// late to decode it: every such texture is known from its creation (directDecodeHeapMembers).
static MTLResourceID directArgumentID(NAMDirectTexture* texture);
static void directNoteHeapTexture(NAMDirectTexture* texture)
{
    if (texture.heap && directReadsCompanion(texture))
        directArgumentID(texture);
}

// The 2D images one level holds: faces and array slices, or the depth planes of a 3D texture.
static NSUInteger directCodedSlices(NAMDirectTexture* texture, NSUInteger level)
{
    return texture.textureType == MTLTextureType3D ? std::max<NSUInteger>(1, texture.depth >> level)
                                                   : texture.numFaces * texture.arrayLength;
}

// One level of a 3D texture through `format`; a pass and volume_*_fs name the plane.
static NAMDirectTexture* directVolumeLevel(NAMDirectTexture* texture, MTLPixelFormat format, NSUInteger level)
{
    auto* view = (NAMDirectTexture*)[texture newTextureViewWithPixelFormat:format textureType:MTLTextureType3D
        levels:NSMakeRange(level, 1) slices:NSMakeRange(0, 1)
        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                              MTLTextureSwizzleAlpha)];
    if (!view)
        throw std::runtime_error("Direct extended-range volume has no raw view");
    return view;
}

// The raw texels of one plane: an ordinary UNORM texture over the same memory.
static NAMDirectTexture* directRawPlane(NAMDirectTexture* texture, const tex::VideoCodec& codec, unsigned plane,
                                        NSUInteger level, NSUInteger slice)
{
    const auto format = MTLPixelFormat(tex::format_info(codec.raw[plane]).metal);
    if (texture.textureType == MTLTextureType3D)
        return directVolumeLevel(texture, format, level);
    if (tex::format_info(texture->layout->spec().format).numeric == tex::Numeric::XR) {
        auto* view = (NAMDirectTexture*)[texture newTextureViewWithPixelFormat:format textureType:MTLTextureType2D
            levels:NSMakeRange(level, 1) slices:NSMakeRange(slice, 1)
            swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                                  MTLTextureSwizzleAlpha)];
        if (!view)
            throw std::runtime_error("Direct extended-range texture has no raw view");
        return view;
    }
    NAMDirectTexture* root = texture->_rootTexture ?: texture;
    auto mip = root->layout->mips().front();
    if (codec.kind == PIANO_VIDEO_PVRTC) {
        mip = texture->layout->mips()[level];
        mip.offset += slice * texture->layout->layer_stride(u32(level));
    }
    const auto& import = root->layout->spec().linear_import;
    if (plane && (!import || !import->chroma_pitch))
        throw std::runtime_error("Direct video texture has no second plane");
    auto* memory = root.buffer;
    if (!memory) {
        memory = [NAMDirectBuffer new];
        memory.device = root.device;
        memory.resourceOptions = root.resourceOptions;
        memory.length = render::unwrap(root->backing.get()).size();
        memory->backing = root->backing;
    }
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:codec.elements(plane, u32(std::max<NSUInteger>(1, texture.width >> level)))
        height:codec.rows(plane, u32(std::max<NSUInteger>(1, texture.height >> level))) mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    const char* cause = "Direct video plane layout";
    auto layout = tryDirectTextureLayout(desc, codec.raw[plane], cause, false,
        plane ? import->chroma_offset : mip.offset, plane ? import->chroma_pitch : mip.row_pitch);
    if (!layout)
        throw std::runtime_error(cause);
    auto* result = metalTexture(root.device, desc, std::move(*layout), memory, nullptr, 0, "op=videoPlane");
    if (!result)
        throw std::runtime_error("Direct video plane has no texture");
    return result;
}

@implementation NAMDirectCompanion
@end

static NAMDirectCompanion* directCompanion(NAMDirectTexture* texture, const tex::VideoCodec& codec)
{
    @synchronized(texture) {
        if (texture->_companion)
            return texture->_companion;
        MTLTextureDescriptor* desc = [texture.descriptor copy];
        desc.pixelFormat = MTLPixelFormat(tex::format_info(codec.image).metal);
        desc.usage = codec.sampled == codec.image
            ? MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget
            : MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView | MTLTextureUsageRenderTarget;
        desc.storageMode = MTLStorageModePrivate;
        desc.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                                     MTLTextureSwizzleAlpha);
        auto* companion = [NAMDirectCompanion new];
        companion->image = (NAMDirectTexture*)[texture.device newTextureWithDescriptor:desc];
        if (!companion->image)
            throw std::runtime_error("Direct companion image allocation failed");
        companion->sampled = texture->layout->swizzle() == tex::identity_swizzle && codec.sampled == codec.image ? companion->image :
            (NAMDirectTexture*)[companion->image newTextureViewWithPixelFormat:MTLPixelFormat(tex::format_info(codec.sampled).metal)
                textureType:desc.textureType
                levels:NSMakeRange(0, texture.mipmapLevelCount) slices:NSMakeRange(0, texture.numFaces * texture.arrayLength)
                swizzle:texture.swizzle];
        if (!companion->sampled)
            throw std::runtime_error("Direct companion view creation failed");
        texture->_companion = companion;
        return companion;
    }
}

// A pipeline with one colour attachment of `format`, or one depth attachment.
static id<MTLRenderPipelineState> directCodecPipeline(id<MTLDevice> device, NSString* fragment, MTLPixelFormat format,
                                                      bool depth = false, NSUInteger samples = 1)
{
    static std::mutex* mutex = new std::mutex;
    static NSMutableDictionary* pipelines = [NSMutableDictionary dictionary];
    static id<MTLLibrary> library;
    NSArray* key = @[[NSValue valueWithNonretainedObject:device], fragment, @(format), @(samples)];
    std::lock_guard lock(*mutex);
    if (id<MTLRenderPipelineState> known = pipelines[key])
        return known;
    NSError* error = nil;
    if (!library || library.device != device) {
        const auto bytes = piano::a830::video_codec_library();
        library = metalLibrary(device, [NSData dataWithBytesNoCopy:const_cast<std::byte*>(bytes.data()) length:bytes.size()
                                                      freeWhenDone:NO], @"video-codec", nil, &error, false);
    }
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.label = @"video-codec";
    desc.vertexFunction = [library newFunctionWithName:@"video_codec_vs"];
    desc.fragmentFunction = [library newFunctionWithName:fragment];
    desc.rasterSampleCount = samples;
    if (depth)
        desc.depthAttachmentPixelFormat = format;
    else
        desc.colorAttachments[0].pixelFormat = format;
    id<MTLRenderPipelineState> state = library ? [device newRenderPipelineStateWithDescriptor:desc error:&error] : nil;
    if (!state)
        throw std::runtime_error(error.localizedDescription.UTF8String ?: "Direct video conversion pipeline failed");
    pipelines[key] = state;
    return state;
}

static void directCodecPass(NAMDirectCommandBuffer* commands, NSString* fragment, NAMDirectTexture* target, NSUInteger level,
                            NSUInteger slice, NAMDirectTexture* first, NAMDirectTexture* second, const piano_video_codec& uniforms)
{
    auto pipeline = directCodecPipeline(commands.device, fragment, target.pixelFormat);
    auto* pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].level = level;
    if (target.textureType == MTLTextureType3D)
        pass.colorAttachments[0].depthPlane = slice;
    else
        pass.colorAttachments[0].slice = slice;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare; // the draw covers the image
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder)
        return; // the command buffer has failed and says why
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentTexture:first atIndex:0];
    [encoder setFragmentTexture:second ?: first atIndex:1];
    [encoder setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}

// A draw per slice: every sample into a texture that has as many, or a pixel's first, nearest or farthest one into a
// texture with one (MTLMultisampleDepthResolveFilter).
static void directDepthCopy(NAMDirectCommandBuffer* commands, const DirectConversion& item)
{
    static id<MTLDepthStencilState> always;
    [commands recordConversions:^{
        auto* device = commands.device;
        const NSUInteger samples = item.resolve.sampleCount;
        const bool single = item.texture.sampleCount == 1;
        auto pipeline = directCodecPipeline(device, single ? @"depth_texel_fs" : samples > 1 ? @"depth_samples_fs" : @"depth_resolve_fs",
                                            item.resolve.pixelFormat, true, samples);
        const auto type = single ? MTLTextureType2D : MTLTextureType2DMultisample;
        id<MTLDepthStencilState> state;
        @synchronized(NAMDirectCompanion.class) {
            if (always.device != device) {
                auto* desc = [MTLDepthStencilDescriptor new];
                desc.depthWriteEnabled = YES;
                always = [device newDepthStencilStateWithDescriptor:desc];
            }
            state = always;
        }
        piano_video_codec uniforms{};
        uniforms.plane = u32(item.filter);
        const NSUInteger width = std::max<NSUInteger>(1, item.resolve.width >> item.resolveLevel);
        const NSUInteger height = std::max<NSUInteger>(1, item.resolve.height >> item.resolveLevel);
        for (NSUInteger slice = 0; slice < item.slices; ++slice) {
            auto* source = item.texture.textureType == type && item.texture.mipmapLevelCount == 1 ? item.texture :
                (NAMDirectTexture*)[item.texture newTextureViewWithPixelFormat:item.texture.pixelFormat
                    textureType:type levels:NSMakeRange(item.level, 1) slices:NSMakeRange(item.slice + slice, 1)];
            auto* pass = [MTLRenderPassDescriptor new];
            pass.renderTargetWidth = item.width;
            pass.renderTargetHeight = item.height;
            pass.depthAttachment.texture = item.resolve;
            pass.depthAttachment.level = item.resolveLevel;
            pass.depthAttachment.slice = item.resolveSlice + slice;
            pass.depthAttachment.loadAction = item.width == width && item.height == height ? MTLLoadActionDontCare : MTLLoadActionLoad;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            if (!encoder)
                return; // the command buffer has failed and says why
            [encoder setRenderPipelineState:pipeline];
            [encoder setDepthStencilState:state];
            [encoder setFragmentTexture:source atIndex:0];
            [encoder setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        }
    }];
}

static piano_video_codec directCodecUniforms(NAMDirectTexture* texture, const tex::VideoCodec& codec, NSUInteger level)
{
    return tex::video_uniforms(codec, texture->_videoMatrix, texture->_chromaSite, u32(std::max<NSUInteger>(1, texture.width >> level)),
                               u32(std::max<NSUInteger>(1, texture.height >> level)));
}

// `hold`: the pass that follows loads the picture and stores it again, so chroma must come back unchanged.
static void directDecode(NAMDirectCommandBuffer* commands, NAMDirectTexture* texture, const tex::VideoCodec& codec,
                         NSUInteger level, NSUInteger slice, bool hold)
{
    auto uniforms = directCodecUniforms(texture, codec, level);
    if (hold)
        uniforms.flags |= PIANO_VIDEO_HOLD;
    uniforms.slice = u32(slice);
    NSString* fragment = codec.kind == PIANO_VIDEO_PVRTC ? @"pvrtc_decode_fs" :
        texture.textureType == MTLTextureType3D ? @"volume_decode_fs" : @"video_decode_fs";
    auto* companion = directCompanion(texture, codec);
    auto* first = directRawPlane(texture, codec, 0, level, slice);
    auto* second = codec.planes > 1 ? directRawPlane(texture, codec, 1, level, slice) : nil;
    [commands recordConversions:^{
        directCodecPass(commands, fragment, companion->image, level, slice, first, second, uniforms);
    }];
}

static void directEncode(NAMDirectCommandBuffer* commands, NAMDirectTexture* texture, const tex::VideoCodec& codec,
                         NSUInteger level, NSUInteger slice)
{
    auto uniforms = directCodecUniforms(texture, codec, level);
    auto* image = directCompanion(texture, codec)->image;
    const bool volume = texture.textureType == MTLTextureType3D;
    uniforms.slice = u32(slice);
    auto* source = volume ? directVolumeLevel(image, image.pixelFormat, level) :
        image.mipmapLevelCount == 1 && image.textureType == MTLTextureType2D ? image :
        (NAMDirectTexture*)[image newTextureViewWithPixelFormat:image.pixelFormat textureType:MTLTextureType2D
            levels:NSMakeRange(level, 1) slices:NSMakeRange(slice, 1)];
    for (unsigned plane = 0; plane < codec.planes; ++plane) {
        uniforms.plane = plane;
        auto* target = directRawPlane(texture, codec, plane, level, slice);
        [commands recordConversions:^{
            directCodecPass(commands, volume ? @"volume_encode_fs" : @"video_encode_fs", target, 0, volume ? slice : 0, source, nil, uniforms);
        }];
    }
}

static bool directShaderWritesCoded(NAMDirectTexture* texture)
{
    return texture.descriptor.usage & (MTLTextureUsageShaderWrite | kDirectTextureUsageBlockWritesOnly);
}

// An A8 texture that shaders may write, in a buffer without the padding of its last row. Metal makes one over
// offset + (height - 1) * bytesPerRow + width bytes (its validation: "Length required by texture offset, bytes per
// row, height and array length"), but the texture unit takes whole rows of an A8 plane: no shader may address it.
static bool directTightPlane(NAMDirectTexture* texture)
{
    if (!texture || !texture->layout || !texture->backing || !texture.buffer || !directShaderWritesCoded(texture) ||
        texture->layout->spec().format != tex::Format::a8_unorm)
        return false;
    return std::min<uint64_t>(texture.buffer.length, render::unwrap(texture->backing.get()).size()) < texture->layout->size_bytes();
}

// The root texture's companion; a view's is a view of it.
static NAMDirectCompanion* directTightCompanion(NAMDirectTexture* texture)
{
    NAMDirectTexture* root = texture->_rootTexture ?: texture;
    @synchronized(root) {
        if (texture->_companion)
            return texture->_companion;
        if (!root->_companion) {
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:root.pixelFormat width:root.width
                                                                           height:root.height mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
            desc.storageMode = MTLStorageModePrivate;
            auto* companion = [NAMDirectCompanion new];
            companion->image = (NAMDirectTexture*)[root.device newTextureWithDescriptor:desc];
            if (!companion->image)
                throw std::runtime_error("Direct companion image allocation failed");
            root->_companion = companion;
        }
        auto* companion = [NAMDirectCompanion new];
        companion->image = companion->sampled = root->_companion->image;
        if (texture->layout->swizzle() != tex::identity_swizzle || texture.pixelFormat != root.pixelFormat ||
            texture.textureType != MTLTextureType2D)
            companion->sampled = (NAMDirectTexture*)[companion->image newTextureViewWithPixelFormat:texture.pixelFormat
                textureType:texture.textureType levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:texture.swizzle];
        if (!companion->sampled)
            throw std::runtime_error("Direct companion view creation failed");
        return texture->_companion = companion;
    }
}

// Copies the rows a tight plane has, never the padding behind its last one.
static void directCopyTightPlane(NAMDirectCommandBuffer* commands, NAMDirectTexture* root, bool back)
{
    [commands recordConversions:^{
        auto* image = root->_companion->image;
        auto encoder = [commands blitCommandEncoder];
        const auto size = MTLSizeMake(root.width, root.height, 1);
        const auto bytes = root.bufferBytesPerRow * (root.height - 1) + root.width;
        if (back)
            [encoder copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:{} sourceSize:size toBuffer:root.buffer
                   destinationOffset:root.bufferOffset destinationBytesPerRow:root.bufferBytesPerRow destinationBytesPerImage:bytes];
        else
            [encoder copyFromBuffer:root.buffer sourceOffset:root.bufferOffset sourceBytesPerRow:root.bufferBytesPerRow
                sourceBytesPerImage:bytes sourceSize:size toTexture:image destinationSlice:0 destinationLevel:0 destinationOrigin:{}];
        [encoder endEncoding];
    }];
}

static NAMDirectTexture* directTightTexture(NAMDirectEncoder* encoder, NAMDirectTexture* texture, bool writes)
{
    NAMDirectTexture* root = texture->_rootTexture ?: texture;
    auto* companion = directTightCompanion(texture);
    auto found = std::ranges::find_if(encoder->_conversions, [&](const auto& item) { return item.texture == root; });
    if (found == encoder->_conversions.end()) {
        directCopyTightPlane(encoder.commandBuffer, root, false);
        encoder->_conversions.push_back({root, 0, 1, 0, 1, false});
        found = encoder->_conversions.end() - 1;
    }
    found->write = found->write || writes;
    return companion->sampled;
}

// What a shader of `encoder` binds for `texture`. `writes`: the shader may store to it (XR formats; a store to
// a video format has no effect on Apple's device either). Decodes once per encoder.
static NAMDirectTexture* directShaderTexture(NAMDirectEncoder* encoder, NAMDirectTexture* texture, bool writes)
{
    if (directTightPlane(texture))
        return directTightTexture(encoder, texture, writes);
    const auto codec = directCodec(texture);
    if (!codec)
        return texture;
    auto* companion = directCompanion(texture, *codec);
    auto found = std::ranges::find_if(encoder->_conversions, [&](const auto& item) { return item.texture == texture; });
    if (found == encoder->_conversions.end()) {
        for (NSUInteger level = 0; level < texture.mipmapLevelCount; ++level)
            for (NSUInteger slice = 0; slice < directCodedSlices(texture, level); ++slice)
                directDecode(encoder.commandBuffer, texture, *codec, level, slice, false);
        encoder->_conversions.push_back({texture, 0, texture.mipmapLevelCount, 0, directCodedSlices(texture, 0), false});
        found = encoder->_conversions.end() - 1;
    }
    found->write = found->write || (writes && codec->extended());
    return companion->sampled;
}

// A draw samples XR texels in place (gfx_texture_classes).
static bool directSampledInPlace(NAMDirectTexture* texture)
{
    return tex::format_info(texture->layout->spec().format).numeric == tex::Numeric::XR && !directShaderWritesCoded(texture);
}

// Whether a draw samples the texture through another object (directDrawTexture).
static bool directConvertedInDraw(__unsafe_unretained NAMDirectTexture* texture)
{
    return texture->_convertedInDraw.get([&] {
        return directTightPlane(texture) || (directCodec(texture) && !directSampledInPlace(texture));
    });
}

static NAMDirectTexture* directDrawTexture(NAMDirectEncoder* encoder, NAMDirectTexture* texture)
{
    if (directTightPlane(texture))
        return directTightTexture(encoder, texture, true);
    return !directCodec(texture) || directSampledInPlace(texture) ? texture
        : directShaderTexture(encoder, texture, directShaderWritesCoded(texture));
}

// A kernel reads XR texels in place, and every other coded format through its companion.
static NAMDirectTexture* directKernelTexture(NAMDirectEncoder* encoder, NAMDirectTexture* texture, bool writes)
{
    const auto codec = directCodec(texture);
    writes = writes && (codec || directTightPlane(texture)) && directShaderWritesCoded(texture);
    return directReadsCompanion(texture) || writes ? directShaderTexture(encoder, texture, writes) : texture;
}

// Publishes what the ended encoder wrote into companions.
static void directFinishConversions(NAMDirectEncoder* encoder)
{
    if (encoder->_conversions.empty())
        return;
    auto conversions = std::exchange(encoder->_conversions, {});
    try {
        for (const auto& item : conversions)
            if (item.resolve && item.write)
                directDepthCopy(encoder.commandBuffer, item);
        for (const auto& item : conversions)
            if (item.write && !item.resolve && !directCodec(item.texture))
                directCopyTightPlane(encoder.commandBuffer, item.texture, true);
        for (const auto& item : conversions)
            for (NSUInteger level = item.level; item.write && !item.resolve && directCodec(item.texture) && level < item.level + item.levels; ++level)
                for (NSUInteger slice = item.slice; slice < std::min(item.slice + item.slices, directCodedSlices(item.texture, level)); ++slice)
                    directEncode(encoder.commandBuffer, item.texture, *directCodec(item.texture), level, slice);
    } catch (const std::exception& error) {
        [encoder.commandBuffer fail:@(error.what())];
    }
}

// Loading a colour is not a write. In particular a matrix-less texture reads (Y, Cb, Cr) but stores
// (G, B, R). Even an otherwise exact round trip would rotate the channels. Leave the raw bytes alone
// when no draw was recorded. A clear or resolve still produces a result without a draw.
static void directFinishRenderConversions(NAMDirectEncoder* encoder, NSUInteger draws, const piano_render_pass_desc* deferred)
{
    for (auto& item : encoder->_conversions) {
        if (item.color < 0)
            continue;
        if ((item.loaded && !draws) || (deferred && !(deferred->colors[item.color].store & item.action)))
            item.write = false;
    }
    directFinishConversions(encoder);
}

// The storage of an attachment that has no memory to encode into: the companion's format. A two-plane YCbCr or RGB
// format has none, it exists over an IOSurface only (Apple's device returns nil without one, memoryless too).
static std::optional<tex::Format> directAttachmentStorage(MTLTextureDescriptor* desc, tex::Format format)
{
    const auto codec = tex::video_codec(format);
    if (!codec || codec->kind == PIANO_VIDEO_PVRTC || (codec->planes > 1 && !codec->extended()))
        return std::nullopt;
    if (desc.storageMode == MTLStorageModeMemoryless || (codec->extended() && desc.sampleCount > 1))
        return codec->image;
    return std::nullopt;
}

static bool directStoresCompanion(NAMDirectTexture* texture)
{
    const auto known = texture ? directFormat(texture.pixelFormat) : std::nullopt;
    return known && texture->layout && tex::video_codec(known->texture) && !directCodec(texture);
}

static DirectAttachmentFacts directAttachmentFacts(__unsafe_unretained NAMDirectTexture* texture)
{
    return texture->_attachment.get([&] {
        return DirectAttachmentFacts{u32(texture.pixelFormat), u32(texture.sampleCount),
                                     directCodec(texture) || directStoresCompanion(texture)};
    });
}

// What directConvertedPass replaces. The texture may still be a foreign one, or nil.
static bool directConvertedAttachment(__unsafe_unretained id<MTLTexture> texture)
{
    return texture && [texture isKindOfClass:NAMDirectTexture.class] &&
           directAttachmentFacts((NAMDirectTexture*)texture).converted;
}

// Whether a pass has a 16-bit depth beside a stencil. The textures may still be foreign ones, or nil.
static bool directSplitDepth16(__unsafe_unretained id<MTLTexture> depth, __unsafe_unretained id<MTLTexture> stencil)
{
    return stencil && [depth isKindOfClass:NAMDirectTexture.class] &&
           directDepth16BesideStencil(u32(directAttachmentFacts((NAMDirectTexture*)depth).format), true);
}

// A texture like `texture` to draw into, of another format or with memory.
static NAMDirectTexture* directNewAttachment(NAMDirectTexture* texture, MTLPixelFormat format, bool memoryless)
{
    MTLTextureDescriptor* desc = [texture.descriptor copy];
    desc.pixelFormat = format;
    desc.storageMode = memoryless ? MTLStorageModeMemoryless : MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | (memoryless ? 0 : MTLTextureUsageShaderRead);
    auto* image = (NAMDirectTexture*)[texture.device newTextureWithDescriptor:desc];
    if (!image)
        throw std::runtime_error("Direct attachment allocation failed");
    return image;
}

// The 32-bit image a texture's split passes draw into. Without memory where nothing goes in or comes out of it.
static NAMDirectTexture* directSplitDepthImage(NAMDirectTexture* texture, bool memoryless)
{
    @synchronized(texture) {
        if (auto* known = texture->_splitDepth[memoryless])
            return known;
        return texture->_splitDepth[memoryless] = directNewAttachment(texture, MTLPixelFormatDepth32Float, memoryless);
    }
}

// The area a pass draws: the least of its attachments' levels and the size it asks for.
static MTLSize directPassArea(MTLRenderPassDescriptor* descriptor)
{
    MTLSize area = MTLSizeMake(descriptor.renderTargetWidth ?: NSUIntegerMax, descriptor.renderTargetHeight ?: NSUIntegerMax, 1);
    const auto fit = [&](MTLRenderPassAttachmentDescriptor* input) {
        if (id<MTLTexture> texture = input.texture) {
            area.width = std::min(area.width, std::max<NSUInteger>(1, texture.width >> input.level));
            area.height = std::min(area.height, std::max<NSUInteger>(1, texture.height >> input.level));
        }
    };
    for (NSUInteger i = 0; i < 8; ++i)
        fit(descriptor.colorAttachments[i]);
    fit(descriptor.depthAttachment);
    fit(descriptor.stencilAttachment);
    return area;
}

// Draws the depth of a pass elsewhere, or stores its samples, where the hardware cannot do what it asks for: 16-bit
// depth beside a stencil, and a resolve with a min or max filter. directDepthCopy does the rest, before the pass (what it
// loads) and after it.
static void directReplacedDepth(NAMDirectCommandBuffer* commands, MTLRenderPassDescriptor* __strong& pass,
                                MTLRenderPassDescriptor* descriptor, std::vector<DirectConversion>& after)
{
    auto* input = descriptor.depthAttachment;
    const auto action = input.storeAction;
    const auto filter = input.depthResolveFilter;
    if (![input.texture isKindOfClass:NAMDirectTexture.class] || action > MTLStoreActionUnknown)
        return;
    auto* texture = (NAMDirectTexture*)input.texture;
    const bool open = action == MTLStoreActionUnknown;
    const bool split = directSplitDepth16(texture, descriptor.stencilAttachment.texture);
    const bool resolves = [input.resolveTexture isKindOfClass:NAMDirectTexture.class] &&
                          (open || (action & MTLStoreActionMultisampleResolve));
    const bool filtered = resolves && (filter == MTLMultisampleDepthResolveFilterMin || filter == MTLMultisampleDepthResolveFilterMax);
    if (!split && !filtered)
        return;
    const NSUInteger layers = std::max<NSUInteger>(1, descriptor.renderTargetArrayLength);
    const auto area = directPassArea(descriptor);
    // Bounds, before the pass runs: the draws address this level and these slices.
    const NSUInteger slices = texture.numFaces * texture.arrayLength;
    if (input.level >= texture.mipmapLevelCount || input.slice >= slices || layers > slices - input.slice)
        throw std::invalid_argument("invalid Direct depth attachment");
    auto* resolve = resolves ? (NAMDirectTexture*)input.resolveTexture : nil;
    if (resolve && (texture.sampleCount < 2 || resolve.sampleCount != 1 || resolve.pixelFormat != texture.pixelFormat ||
        resolve.storageMode == MTLStorageModeMemoryless || input.resolveLevel >= resolve.mipmapLevelCount ||
        resolve.textureType == MTLTextureType3D || input.resolveSlice >= resolve.numFaces * resolve.arrayLength ||
        layers > resolve.numFaces * resolve.arrayLength - input.resolveSlice ||
        std::max<NSUInteger>(1, resolve.width >> input.resolveLevel) < area.width ||
        std::max<NSUInteger>(1, resolve.height >> input.resolveLevel) < area.height))
        throw std::invalid_argument("invalid Direct resolve attachment");
    if (!pass)
        pass = [descriptor copy];
    const bool memory = texture.storageMode != MTLStorageModeMemoryless;
    auto* samples = texture;
    if (split) {
        const bool loads = memory && input.loadAction == MTLLoadActionLoad;
        const bool stores = memory && (open || (action & MTLStoreActionStore));
        // The samples of a memoryless texture belong to one pass: another queue may be drawing into it too.
        samples = !memory && resolves ? directNewAttachment(texture, MTLPixelFormatDepth32Float, false)
                                      : directSplitDepthImage(texture, !loads && !stores && !resolves);
        if (loads)
            directDepthCopy(commands, {texture, input.level, 1, input.slice, layers, true, samples, input.level, input.slice, area.width, area.height});
        if (stores)
            after.push_back({samples, input.level, 1, input.slice, layers, !open, texture, input.level, input.slice, area.width, area.height,
                             MTLMultisampleDepthResolveFilterSample0, MTLStoreActionStore});
    } else if (!memory) {
        // The samples have to outlive the pass.
        samples = directNewAttachment(texture, texture.pixelFormat, false);
        if (pass.stencilAttachment.texture == texture)
            pass.stencilAttachment.texture = samples;
    }
    pass.depthAttachment.texture = samples;
    pass.depthAttachment.resolveTexture = nil;
    if (!open && action != MTLStoreActionDontCare)
        pass.depthAttachment.storeAction = MTLStoreActionStore;
    if (resolve)
        after.push_back({samples, 0, 1, input.slice, layers, !open, resolve, input.resolveLevel, input.resolveSlice,
                         area.width, area.height, filter, MTLStoreActionMultisampleResolve});
}

// The pass with every coded colour attachment replaced by its companion. Records the decodes the pass needs
// before it, and in `after` what to encode when it ends.
static MTLRenderPassDescriptor* directConvertedPass(NAMDirectCommandBuffer* commands, MTLRenderPassDescriptor* descriptor,
                                                    std::vector<DirectConversion>& after)
{
    MTLRenderPassDescriptor* pass = nil;
    directReplacedDepth(commands, pass, descriptor, after);
    const auto replace = [&](NAMDirectTexture* texture, NSUInteger level, NSUInteger slice, NSUInteger color,
                             bool load, bool store, MTLStoreAction action) -> NAMDirectTexture* {
        if (directStoresCompanion(texture)) {
            const auto format = MTLPixelFormat(tex::format_info(texture->layout->spec().format).metal);
            // A memoryless texture has no texels to view, and nothing of it outlives the pass: another one serves.
            if (texture.storageMode == MTLStorageModeMemoryless)
                return directNewAttachment(texture, format, true);
            return (NAMDirectTexture*)[texture newTextureViewWithPixelFormat:format];
        }
        const auto codec = directCodec(texture);
        const NSUInteger layers = std::max<NSUInteger>(1, descriptor.renderTargetArrayLength);
        // Bounds: the attachment must exist before its planes are addressed.
        if (level >= texture.mipmapLevelCount || layers > directCodedSlices(texture, level) ||
            slice > directCodedSlices(texture, level) - layers)
            throw std::invalid_argument("Direct coded attachment subresource is out of bounds");
        const NSUInteger width = std::max<NSUInteger>(1, texture.width >> level), height = std::max<NSUInteger>(1, texture.height >> level);
        const bool partial = (descriptor.renderTargetWidth && descriptor.renderTargetWidth < width) ||
                             (descriptor.renderTargetHeight && descriptor.renderTargetHeight < height);
        for (NSUInteger i = 0; (load || partial) && i < layers; ++i)
            directDecode(commands, texture, *codec, level, slice + i, true);
        if (store) {
            auto& item = after.emplace_back(DirectConversion{texture, level, 1, slice, layers, true});
            item.color = int8_t(color);
            item.loaded = load;
            item.action = action;
        }
        return directCompanion(texture, *codec)->image;
    };
    for (NSUInteger i = 0; i < 8; ++i) {
        auto* input = descriptor.colorAttachments[i];
        if (!directConvertedAttachment(input.texture) && !directConvertedAttachment(input.resolveTexture))
            continue;
        if (!pass)
            pass = [descriptor copy];
        auto* output = pass.colorAttachments[i];
        const auto action = input.storeAction;
        if (directConvertedAttachment(input.texture)) {
            auto* texture = (NAMDirectTexture*)input.texture;
            const auto codec = tex::video_codec(directFormat(texture.pixelFormat)->texture);
            output.texture = replace(texture, input.level, texture.textureType == MTLTextureType3D ? input.depthPlane : input.slice,
                i, input.loadAction == MTLLoadActionLoad,
                action != MTLStoreActionDontCare && action != MTLStoreActionMultisampleResolve, MTLStoreActionStore);
            auto clear = input.clearColor;
            if (codec->extended()) {
                const auto limits = gfx_xr_limits(gfx_extended_range(directExtendedRange(*codec)), true);
                for (double* value : {&clear.red, &clear.green, &clear.blue})
                    *value = std::clamp(std::isnan(*value) ? 0 : *value, double(limits.low), double(limits.high));
                clear.alpha = std::clamp(std::isnan(clear.alpha) ? 0 : clear.alpha, 0.0, 1.0);
            }
            if (!codec->alpha)
                clear.alpha = 1;
            output.clearColor = clear;
        }
        if (directConvertedAttachment(input.resolveTexture))
            output.resolveTexture = replace((NAMDirectTexture*)input.resolveTexture, input.resolveLevel,
                input.resolveTexture.textureType == MTLTextureType3D ? input.resolveDepthPlane : input.resolveSlice, i, false,
                action != MTLStoreActionDontCare && action != MTLStoreActionStore, MTLStoreActionMultisampleResolve);
    }
    return pass ?: descriptor;
}

// The matrix a texture converts with: the descriptor's, or the one the IOSurface asks for. 0: its planes hold components.
static uint8_t directVideoMatrix(MTLTextureDescriptor* desc, IOSurfaceRef surface)
{
    static const SEL selector = sel_registerName("colorSpaceConversionMatrix");
    const NSUInteger chosen = [desc respondsToSelector:selector] ? ((NSUInteger (*)(id, SEL))objc_msgSend)(desc, selector) : 0;
    if (chosen || !surface || IOSurfaceGetPixelFormat(surface) == tex::render_box_planes)
        return uint8_t(std::min<NSUInteger>(chosen, 15));
    auto standard = tex::VideoStandard::bt601;
    id value = CFBridgingRelease(IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix")));
    if ([value isKindOfClass:NSString.class]) {
        if ([value isEqualToString:@"ITU_R_709_2"] || [value isEqualToString:@"SMPTE_240M_1995"])
            standard = tex::VideoStandard::bt709;
        else if ([value isEqualToString:@"ITU_R_2020"])
            standard = tex::VideoStandard::bt2020;
    }
    return uint8_t(tex::video_matrix(standard, tex::video_full_range(IOSurfaceGetPixelFormat(surface))));
}

static tex::ChromaSite directChromaSite(IOSurfaceRef surface)
{
    id value = surface ? CFBridgingRelease(IOSurfaceCopyValue(surface, CFSTR("IOSurfaceChromaLocationTopField"))) : nil;
    return tex::chroma_site([value isKindOfClass:NSString.class] ? [value UTF8String] : "");
}

struct DirectVideoPlanes {
    uint64_t offset[2]{}, pitch[2]{}, size = 0;
};

static uint64_t directVideoRowBytes(const tex::VideoCodec& codec, unsigned plane, uint32_t width)
{
    return uint64_t(codec.elements(plane, width)) * tex::format_info(codec.raw[plane]).bytes;
}

// What keeps `desc` from being a video texture, or null.
static const char* directVideoRefusal(MTLTextureDescriptor* desc, const tex::VideoCodec& codec, bool surface)
{
    if (desc.textureType != MTLTextureType2D || desc.mipmapLevelCount != 1 || desc.arrayLength != 1 || desc.sampleCount != 1 ||
        !desc.width || !desc.height || std::max(desc.width, desc.height) > 16384)
        return "Direct video textures are single 2D images";
    return codec.planes == 2 && !codec.extended() && !surface ? "two-plane video formats need an IOSurface" : nullptr;
}

// The planes of a video texture one after the other in memory of its own (a buffer or a place in a heap).
static DirectVideoPlanes directVideoPlanes(MTLTextureDescriptor* desc, const tex::VideoCodec& codec)
{
    DirectVideoPlanes result;
    for (unsigned p = 0; p < codec.planes; ++p) {
        result.offset[p] = result.size;
        result.pitch[p] = (directVideoRowBytes(codec, p, u32(desc.width)) + 63) / 64 * 64;
        result.size += (result.pitch[p] * codec.rows(p, u32(desc.height)) + 63) / 64 * 64;
    }
    return result;
}

static std::optional<tex::TextureLayout> directVideoLayout(MTLTextureDescriptor* desc, tex::Format format,
                                                           const DirectVideoPlanes& planes, const char*& cause)
{
    cause = "Direct video texture layout";
    auto layout = tryDirectTextureLayout(desc, format, cause, false, planes.offset[0], planes.pitch[0]);
    if (layout && tex::video_codec(format)->planes > 1) {
        auto spec = layout->spec();
        spec.linear_import->chroma_offset = planes.offset[1];
        spec.linear_import->chroma_pitch = u32(planes.pitch[1]);
        layout = tex::TextureLayout::try_create(spec, cause);
    }
    return layout;
}

// A video texture over an IOSurface, or (surface null) over its own memory. Metal's two-plane YCbCr and RGB
// formats exist only over a surface; the one-plane formats and 550 / 551 also alone, here as one 2D level.
static NAMDirectTexture* directVideoTexture(id<MTLDevice> device, MTLTextureDescriptor* desc, tex::Format format,
                                            IOSurfaceRef surface, NSUInteger plane, const char* context)
{
    const auto codec = *tex::video_codec(format);
    if (const char* refusal = directVideoRefusal(desc, codec, surface))
        return refuseDirectTexture(context, refusal);
    const auto width = u32(desc.width), height = u32(desc.height);
    DirectVideoPlanes layoutPlanes;
    auto& [offset, pitch, size] = layoutPlanes;
    NAMDirectBuffer* memory = nil;
    if (surface) {
        const auto planes = IOSurfaceGetPlaneCount(surface);
        const auto* base = static_cast<const char*>(IOSurfaceGetBaseAddress(surface));
        if (plane || !base || (codec.planes == 1 ? planes > 1 : planes < codec.planes))
            return refuseDirectTexture(context, "Direct IOSurface planes do not match the video format");
        const uint64_t allocation = IOSurfaceGetAllocSize(surface);
        for (unsigned p = 0; p < codec.planes; ++p) {
            const auto* start = planes ? static_cast<const char*>(IOSurfaceGetBaseAddressOfPlane(surface, p)) : base;
            pitch[p] = planes ? IOSurfaceGetBytesPerRowOfPlane(surface, p) : IOSurfaceGetBytesPerRow(surface);
            const uint64_t rows = codec.rows(p, height), limit = planes ? IOSurfaceGetHeightOfPlane(surface, p) : IOSurfaceGetHeight(surface);
            // Bounds: every row of the plane must lie inside the surface's allocation.
            if (start < base || rows > limit || pitch[p] < directVideoRowBytes(codec, p, width) || pitch[p] > UINT32_MAX ||
                (offset[p] = uint64_t(start - base)) >= allocation || (rows - 1) * pitch[p] + directVideoRowBytes(codec, p, width) > allocation - offset[p])
                return refuseDirectTexture(context, "Direct IOSurface texture exceeds its plane");
        }
        const char* cause = nullptr;
        memory = importSurface(device, surface, cause);
        if (!memory)
            return refuseDirectTexture(context, cause);
    } else {
        layoutPlanes = directVideoPlanes(desc, codec);
        memory = (NAMDirectBuffer*)[device newBufferWithLength:size options:desc.resourceOptions];
        if (!memory)
            return refuseDirectTexture(context, "Direct video texture allocation failed");
    }
    const char* cause;
    auto layout = directVideoLayout(desc, format, layoutPlanes, cause);
    if (!layout)
        return refuseDirectTexture(context, cause);
    return metalTexture(device, desc, std::move(*layout), memory, surface, 0, context);
}
