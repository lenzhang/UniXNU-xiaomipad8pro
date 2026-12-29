/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +real +stub

// dm-244: views of texture buffers in other pixel formats. Unreal Engine reads the buffers of its scene in two formats;
// the view was refused (`invalid Direct texture view type, range or storage`) and the scene lost its colours.
//   1. a view of the same texel size has the properties the system device's view has, and so has a view of a view
//   2. its descriptor is the parent's bytes as texels of the view's format, for sampling and for writing, in a compute
//      pass and in a render pass
//   3. a swizzle turns the channels that are read
//   4. a kernel that reads one view and writes another is accepted and retires
//   5. another texel size, another texture type, and a texture buffer view of a plain texture are refused
// The case and its programs follow yzddmr6/onepluspad-2pro-macos 8deeb7b0, tests/metal/conformance/cases/Textures.mm.

namespace dm244Fixture {

constexpr NSUInteger texels = 64, offset = 256;

id<MTLTexture> texelBuffer(id<MTLBuffer> buffer, MTLPixelFormat format)
{
    auto* desc = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:format width:texels
        resourceOptions:buffer.resourceOptions
        usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView];
    return [buffer newTextureWithDescriptor:desc offset:offset bytesPerRow:texels * 4];
}

std::string shape(id<MTLTexture> view, id<MTLBuffer> buffer, id<MTLTexture> parent)
{
    char text[256];
    snprintf(text, sizeof text, "type=%lu format=%lu %lux%lux%lu layers=%lu mips=%lu buffer=%d parent=%d offset=%lu row=%lu",
             (unsigned long)view.textureType, (unsigned long)view.pixelFormat, (unsigned long)view.width,
             (unsigned long)view.height, (unsigned long)view.depth, (unsigned long)view.arrayLength,
             (unsigned long)view.mipmapLevelCount, view.buffer == buffer, view.parentTexture == parent,
             (unsigned long)view.bufferOffset, (unsigned long)view.bufferBytesPerRow);
    return text;
}

struct Descriptors {
    std::array<uint32_t, 8> sampled{}, storage{};
};
Descriptors pack(id<MTLTexture> texture)
{
    const auto desc = [(id)texture sampledDescriptor];
    require(desc.type == uint32_t(tex::TextureType::buffer) + 1 && desc.width == texels && desc.plane_offset == offset &&
            desc.format == texture.pixelFormat, "dm244 a render pass binds the view's own format");
    const auto layout = tex::TextureLayout::create({.format = tex::metalKey(uint32_t(texture.pixelFormat)).value(),
        .type = tex::TextureType::buffer, .width = uint32_t(texels), .linear_import = tex::LinearImport{0, offset}});
    tex::TextureView view;
    for (unsigned i = 0; i < 4; ++i)
        if (desc.swizzle[i])
            view.swizzle[i] = tex::Swizzle(desc.swizzle[i] - 1);
    const auto packed = tex::pack_texture(layout, view, {0x100000000ull, layout.size_bytes()});
    Descriptors out;
    std::copy_n(packed.sampled.begin(), 8, out.sampled.begin());
    std::copy_n(packed.storage.begin(), 8, out.storage.begin());
    return out;
}

} // namespace dm244Fixture

static void dm244(id<MTLDevice> device, char** argv)
{
    using namespace dm244Fixture;
    (void)argv;
    const NSRange one = NSMakeRange(0, 1);
    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
    std::vector<std::string> answers[2];
    id<MTLTexture> words = nil, halves = nil, floats = nil;
    for (id<MTLDevice> each : {device, apple}) {
        if (!each)
            continue;
        auto& answer = answers[each != device];
        auto buffer = [each newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        auto parent = texelBuffer(buffer, MTLPixelFormatR32Uint);
        require(parent != nil, "dm244 texture buffer");
        auto first = [parent newTextureViewWithPixelFormat:MTLPixelFormatRG16Uint];
        auto second = [parent newTextureViewWithPixelFormat:MTLPixelFormatR32Float textureType:MTLTextureTypeTextureBuffer
                                                     levels:one slices:one];
        auto third = [first newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        require(first && second && third, "dm244 a view of a texture buffer was refused");
        answer = {shape(first, buffer, parent), shape(second, buffer, parent), shape(third, buffer, first)};
        if (each == device)
            words = parent, halves = first, floats = second;
    }
    for (size_t i = 0; i < answers[1].size(); ++i)
        require(answers[0][i] == answers[1][i], ("dm244 got " + answers[0][i] + ", the system device " + answers[1][i]).c_str());

    const auto plain = pack(words), half = pack(halves), real = pack(floats);
    require(plain.sampled[0] == half.sampled[0] && plain.sampled[1] == half.sampled[1] && plain.sampled[2] == half.sampled[2] &&
            half.sampled[2] == texels && plain.sampled[3] != half.sampled[3] && plain.sampled[3] != real.sampled[3] &&
            half.sampled[3] != real.sampled[3], "dm244 the same texels under three formats");
    auto turned = [words newTextureViewWithPixelFormat:MTLPixelFormatR32Float textureType:MTLTextureTypeTextureBuffer
        levels:one slices:one
        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleOne, MTLTextureSwizzleRed, MTLTextureSwizzleZero, MTLTextureSwizzleRed)];
    require(turned && pack(turned).sampled[3] != real.sampled[3] &&
            (pack(turned).sampled[3] & 0xff) == (real.sampled[3] & 0xff), "dm244 a swizzled view reads other channels");

    NSError* error = nil;
    auto library = [device newLibraryWithSource:@"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "kernel void run(texture_buffer<float> floats [[texture(0)]],\n"
        "                texture_buffer<uint, access::read_write> halves [[texture(1)]],\n"
        "                device float* out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
        "    out[i] = floats.read(i).x;\n"
        "    halves.write(halves.read(i).yxxx, i);\n"
        "}\n" options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "dm244 compile");
    auto pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"run"] error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "dm244 pipeline");
    auto out = [device newBufferWithLength:texels * 4 options:MTLResourceStorageModeShared];
    auto commands = [[device newCommandQueue] commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setTexture:floats atIndex:0];
    [encoder setTexture:halves atIndex:1];
    [encoder setBuffer:out offset:0 atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(texels, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [encoder endEncoding];
    finish(commands);

    require([words newTextureViewWithPixelFormat:MTLPixelFormatR8Unorm] == nil &&
            [words newTextureViewWithPixelFormat:MTLPixelFormatRGBA32Uint] == nil, "dm244 another texel size is refused");
    for (auto type : {MTLTextureType1D, MTLTextureType2D, MTLTextureType2DArray})
        require([words newTextureViewWithPixelFormat:MTLPixelFormatR32Uint textureType:type levels:one slices:one] == nil,
                "dm244 a texture buffer is no other texture");
    auto* flat = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:texels height:1 mipmapped:NO];
    require([[device newTextureWithDescriptor:flat] newTextureViewWithPixelFormat:MTLPixelFormatR32Uint
                textureType:MTLTextureTypeTextureBuffer levels:one slices:one] == nil, "dm244 a plain texture is no texture buffer");
    require([words newTextureViewWithPixelFormat:MTLPixelFormatR32Float textureType:MTLTextureTypeTextureBuffer
                levels:one slices:NSMakeRange(1, 1)] == nil, "dm244 a texture buffer has one slice");
    printf("dm244 texture buffer views passed (%zu shapes compared with the system device)\n", answers[1].size());
}
