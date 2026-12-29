/* SPDX-License-Identifier: MIT */
// Runs video_codec.metal on this machine's Apple GPU and compares it with what the same GPU does with the
// formats themselves: decode (the texels a shader reads) and encode (the plane bytes a render pass leaves).
// Apple's GPU is the reference; without one the test is skipped. The shaders and the uniforms are the
// ones the driver uses.
#include "../tex/FormatCaps.hpp"
#include "../tex/VideoFormats.hpp"

#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <string>

using namespace piano::a830;

namespace {

constexpr uint32_t W = 48, H = 16;
id<MTLDevice> device;
id<MTLCommandQueue> queue;
id<MTLLibrary> codecs, probes;

void require(bool ok, const std::string& what)
{
    if (!ok) throw std::runtime_error(what);
}

struct Image {
    CVPixelBufferRef pixels = nullptr;
    IOSurfaceRef surface = nullptr;
    id<MTLBuffer> bytes;
    id<MTLTexture> native, planes[2];
    uint64_t offset[2]{};
    uint32_t pitch[2]{};
    ~Image()
    {
        if (pixels) CVPixelBufferRelease(pixels);
        else if (surface) CFRelease(surface);
    }
};

id<MTLTexture> image2d(tex::Format format, uint32_t width, uint32_t height)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(tex::format_info(format).metal)
                                                                    width:width height:height mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModeShared;
    return [device newTextureWithDescriptor:desc];
}

// Raw plane textures are ordinary private copies; the harness moves the bytes between them and the surface.
void planes(Image& image, const tex::VideoCodec& codec, bool to_surface)
{
    IOSurfaceRef surface = image.surface;
    IOSurfaceLock(surface, 0, nullptr);
    for (unsigned p = 0; p < codec.planes; ++p) {
        const auto width = codec.elements(p, W), height = codec.rows(p, H);
        if (!image.planes[p]) image.planes[p] = image2d(codec.raw[p], width, height);
        const bool planar = IOSurfaceGetPlaneCount(surface) != 0;
        auto* base = static_cast<uint8_t*>(planar ? IOSurfaceGetBaseAddressOfPlane(surface, p) : IOSurfaceGetBaseAddress(surface));
        const auto pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, p) : IOSurfaceGetBytesPerRow(surface);
        const auto region = MTLRegionMake2D(0, 0, width, height);
        if (to_surface) [image.planes[p] getBytes:base bytesPerRow:pitch fromRegion:region mipmapLevel:0];
        else [image.planes[p] replaceRegion:region mipmapLevel:0 withBytes:base bytesPerRow:pitch];
    }
    IOSurfaceUnlock(surface, 0, nullptr);
}

// The surface RenderBox gives an opaque layer, which CoreVideo does not know: green in one plane, blue and red in the other.
IOSurfaceRef render_box_surface()
{
    const size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, W), pair = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, 2 * W);
    const size_t second = IOSurfaceAlignProperty(kIOSurfacePlaneOffset, row * H);
    const auto plane = [](size_t bytes, size_t pitch, size_t offset) {
        return @{(id)kIOSurfacePlaneWidth: @(W), (id)kIOSurfacePlaneHeight: @(H), (id)kIOSurfacePlaneBytesPerElement: @(bytes),
                 (id)kIOSurfacePlaneBytesPerRow: @(pitch), (id)kIOSurfacePlaneOffset: @(offset), (id)kIOSurfacePlaneSize: @(pitch * H)};
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfacePixelFormat: @(uint32_t('_RB4')),
        (id)kIOSurfaceAllocSize: @(second + pair * H), (id)kIOSurfacePlaneInfo: @[plane(1, row, 0), plane(2, pair, second)]});
}

void open(Image& image, uint32_t fourcc, MTLPixelFormat format, unsigned matrix, const char* location = nullptr)
{
    if (fourcc == '_RB4') {
        image.surface = render_box_surface();
    } else {
        require(CVPixelBufferCreate(nullptr, W, H, fourcc, (__bridge CFDictionaryRef)@{
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES}, &image.pixels) == 0,
            "create the pixel buffer");
        image.surface = CVPixelBufferGetIOSurface(image.pixels);
    }
    require(image.surface != nullptr, "create the surface");
    if (location)
        IOSurfaceSetValue(image.surface, CFSTR("IOSurfaceChromaLocationTopField"), (__bridge CFStringRef)@(location));
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    desc.pixelFormat = format;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    if (matrix)
        ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setColorSpaceConversionMatrix:"), matrix);
    image.native = [device newTextureWithDescriptor:desc iosurface:image.surface plane:0];
    require(image.native != nil, "Apple's device opens the format");
}

std::vector<uint8_t> surface_bytes(Image& image, const tex::VideoCodec& codec)
{
    std::vector<uint8_t> out;
    IOSurfaceRef surface = image.surface;
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
    for (unsigned p = 0; p < codec.planes; ++p) {
        const bool planar = IOSurfaceGetPlaneCount(surface) != 0;
        auto* base = static_cast<uint8_t*>(planar ? IOSurfaceGetBaseAddressOfPlane(surface, p) : IOSurfaceGetBaseAddress(surface));
        const auto pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, p) : IOSurfaceGetBytesPerRow(surface);
        const auto row = codec.elements(p, W) * tex::format_info(codec.raw[p]).bytes;
        for (uint32_t y = 0; y < codec.rows(p, H); ++y) out.insert(out.end(), base + y * pitch, base + y * pitch + row);
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    return out;
}

void finish(id<MTLCommandBuffer> commands)
{
    [commands commit];
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted, commands.error.description.UTF8String ?: "command buffer");
}

void draw(id<MTLLibrary> library, NSString* vertex, NSString* fragment, id<MTLTexture> target,
          id<MTLTexture> a, id<MTLTexture> b, const void* bytes, size_t length, bool keep = false)
{
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:vertex];
    desc.fragmentFunction = [library newFunctionWithName:fragment];
    desc.colorAttachments[0].pixelFormat = target.pixelFormat;
    if (keep) { // load the target and blend nothing onto it
        desc.colorAttachments[0].blendingEnabled = YES;
        desc.colorAttachments[0].sourceRGBBlendFactor = desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero;
        desc.colorAttachments[0].destinationRGBBlendFactor = desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    }
    NSError* error = nil;
    auto pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "pipeline");
    auto* pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = keep ? MTLLoadActionLoad : MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto commands = [queue commandBuffer];
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentTexture:a atIndex:0];
    [encoder setFragmentTexture:b ?: a atIndex:1];
    [encoder setFragmentBytes:bytes length:length atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    finish(commands);
}

std::vector<float> texels(id<MTLTexture> texture)
{
    static id<MTLComputePipelineState> pipeline;
    NSError* error = nil;
    if (!pipeline) pipeline = [device newComputePipelineStateWithFunction:[probes newFunctionWithName:@"read_all"] error:&error];
    require(pipeline != nil, "read pipeline");
    auto out = [device newBufferWithLength:W * H * 16 options:MTLResourceStorageModeShared];
    auto commands = [queue commandBuffer];
    auto encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setTexture:texture atIndex:0];
    [encoder setBuffer:out offset:0 atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [encoder endEncoding];
    finish(commands);
    const auto* values = static_cast<const float*>(out.contents);
    return {values, values + W * H * 4};
}

struct Case { unsigned format; uint32_t fourcc; unsigned matrix; bool encode = true; const char* location = nullptr; };

void run(const Case& test)
{
    const auto format = tex::metalKey(test.format);
    require(format.has_value(), "catalogue row");
    const auto codec = tex::video_codec(*format);
    require(codec.has_value(), "codec row");
    const std::string name = std::to_string(test.format) + " matrix " + std::to_string(test.matrix) + (test.location ? std::string(" chroma ") + test.location : "");
    Image image;
    open(image, test.fourcc, MTLPixelFormat(test.format), test.matrix, test.location);
    if (!test.matrix && !codec->extended() && !codec->rgb) {
        const auto answer = ((NSUInteger (*)(id, SEL))objc_msgSend)(image.native, sel_registerName("colorSpaceConversionMatrix"));
        require(answer == tex::video_matrix(tex::VideoStandard::bt601, tex::video_full_range(test.fourcc)),
                name + ": the default matrix follows the surface");
    }
    const auto matrix = test.matrix ? test.matrix : tex::video_matrix(tex::VideoStandard::bt601, tex::video_full_range(test.fourcc));
    auto uniforms = tex::video_uniforms(*codec, matrix, tex::chroma_site(test.location ?: ""), W, H);

    // Decode: random codes in every sample, the unused low bits of sixteen-bit samples clear.
    std::mt19937 random(test.format * 31 + test.matrix);
    IOSurfaceRef surface = image.surface;
    IOSurfaceLock(surface, 0, nullptr);
    auto* bytes = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
    for (size_t i = 0; i + 1 < IOSurfaceGetAllocSize(surface); i += 2) {
        uint16_t v = uint16_t(random());
        if (codec->flags & PIANO_VIDEO_TEN_IN_16 || codec->kind == PIANO_VIDEO_XR_WIDE) v &= 0xffc0;
        std::memcpy(bytes + i, &v, 2);
    }
    IOSurfaceUnlock(surface, 0, nullptr);
    planes(image, *codec, false);
    const auto companion = image2d(tex::Format::rgba32_float, W, H);
    draw(codecs, @"video_codec_vs", @"video_decode_fs", companion, image.planes[0], image.planes[1], &uniforms, sizeof uniforms);
    const auto want = texels(image.native), got = texels(companion);
    float worst = 0;
    for (size_t i = 0; i < want.size(); ++i) worst = std::max(worst, std::abs(want[i] - got[i]));
    printf("decode %-14s worst %.5f\n", name.c_str(), worst);
    // Apple's texture unit rounds an interpolated chroma sample to the format's own depth: half a code
    // times the largest coefficient (2.15), and the slope of the sRGB curve at one (2.28) for the twins.
    const bool interpolated = codec->shift_x || codec->shift_y;
    const float bound = (.0004f + (interpolated ? 2.15f * .5f / (codec->ten_bit ? 1023 : 255) : 0)) *
                        (codec->flags & PIANO_VIDEO_SRGB ? 2.3f : 1);
    if (getenv("TEXELS"))
        for (size_t i = 0; i < 16; ++i) printf("  %zu.%zu apple %.4f ours %.4f\n", i / 4, i % 4, want[i], got[i]);
    require(worst < bound, "decode of " + name + " differs from Apple's device");

    // A pass that loads and stores leaves every byte as it was.
    if (!test.encode) return;
    std::vector<uint8_t> before = surface_bytes(image, *codec);
    // Encode: the same picture drawn into the format by Apple, and into the companion's format, then encoded.
    const float seed[4]{float(random() % 7), 0, 0, 0};
    const auto drawn = image2d(codec->image, W, H);
    draw(probes, @"fill_vs", @"fill_fs", drawn, companion, nil, seed, sizeof seed);
    draw(probes, @"fill_vs", @"fill_fs", image.native, companion, nil, seed, sizeof seed);
    const auto apple = surface_bytes(image, *codec);
    require(apple != before, name + ": the draw reached the surface");
    for (unsigned p = 0; p < codec->planes; ++p) {
        uniforms.plane = p;
        draw(codecs, @"video_codec_vs", @"video_encode_fs", image.planes[p], drawn, nil, &uniforms, sizeof uniforms);
    }
    planes(image, *codec, true);
    const auto ours = surface_bytes(image, *codec);
    int difference = 0;
    const auto sample = [&](const std::vector<uint8_t>& data, size_t i, unsigned& count) -> std::array<int, 4> {
        // One sample group per 32-bit word where samples are ten bits, else per byte or half word.
        const auto raw = codec->raw[0];
        if (raw == tex::Format::bgr10a2_unorm || raw == tex::Format::rgb10a2_unorm) {
            if (codec->flags & PIANO_VIDEO_ALPHA && i >= size_t(W) * H * 4) { count = 1; return {data[i]}; }
            uint32_t v; std::memcpy(&v, &data[i], 4); count = 4;
            return {int(v & 1023), int(v >> 10 & 1023), int(v >> 20 & 1023), int(v >> 30)};
        }
        if (codec->flags & PIANO_VIDEO_TEN_IN_16 || codec->kind == PIANO_VIDEO_XR_WIDE) {
            uint16_t v; std::memcpy(&v, &data[i], 2); count = 2; return {v >> 6, v & 63};
        }
        count = 1;
        return {data[i]};
    };
    for (size_t i = 0; i < ours.size();) {
        unsigned n = 0, m = 0;
        const auto a = sample(apple, i, n), b = sample(ours, i, m);
        for (unsigned c = 0; c < n; ++c) difference = std::max(difference, std::abs(a[c] - b[c]));
        i += n;
    }
    printf("encode %-14s worst %d code(s)\n", name.c_str(), difference);
    require(difference <= 1, "encode of " + name + " differs from Apple's device");

    // Load and store: decode with held chroma, encode, and the codes of in-range colours come back.
    uniforms.flags |= PIANO_VIDEO_HOLD;
    const auto held = image2d(codec->image, W, H);
    draw(codecs, @"video_codec_vs", @"video_decode_fs", held, image.planes[0], image.planes[1], &uniforms, sizeof uniforms);
    for (unsigned p = 0; p < codec->planes; ++p) {
        uniforms.plane = p;
        draw(codecs, @"video_codec_vs", @"video_encode_fs", image.planes[p], held, nil, &uniforms, sizeof uniforms);
    }
    planes(image, *codec, true);
    const auto again = surface_bytes(image, *codec);
    const auto changes = [&](const std::vector<uint8_t>& after) {
        size_t moved = 0;
        for (size_t i = 0; i < after.size();) {
            unsigned n = 0, m = 0;
            const auto a = sample(ours, i, n), b = sample(after, i, m);
            for (unsigned c = 0; c < n; ++c) moved += std::abs(a[c] - b[c]) > 1;
            i += n;
        }
        return moved;
    };
    const auto moved = changes(again);
    // Chroma that belongs to one pixel or two, not to a mean of four, can take another pixel of the block out of the RGB
    // range, which no pass can store back. Apple's own load, empty blend and store of the same bytes gives the bound.
    size_t bound_moved = 0;
    if (test.location && moved) {
        for (unsigned p = 0; p < codec->planes; ++p) {
            uniforms.plane = p;
            uniforms.flags &= ~unsigned(PIANO_VIDEO_HOLD);
            draw(codecs, @"video_codec_vs", @"video_encode_fs", image.planes[p], drawn, nil, &uniforms, sizeof uniforms);
        }
        planes(image, *codec, true);
        draw(probes, @"fill_vs", @"fill_fs", image.native, companion, nil, seed, sizeof seed, true);
        bound_moved = changes(surface_bytes(image, *codec));
    }
    printf("reload %-14s moved %zu of %zu, Apple's own %zu\n", name.c_str(), moved, again.size(), bound_moved);
    require(moved <= bound_moved, "a load and a store of " + name + " keep the picture");
}

// The filter a shader samples with: Apple's texture unit against ordinary sampling of the decoded companion, at another
// scale than the picture's. The picture is the one of the tablet's rows (cap.ycbcr.*.linear of tooling/conformance), and
// the bound is the rows' own: 0.012 for eight bits, 0.006 for ten.
void run_filter(const Case& test, NSString* fragment, uint32_t across, uint32_t down)
{
    const auto codec = *tex::video_codec(*tex::metalKey(test.format));
    const std::string name = std::to_string(test.format) + " matrix " + std::to_string(test.matrix) + " " + fragment.UTF8String;
    Image image;
    open(image, test.fourcc, MTLPixelFormat(test.format), test.matrix, test.location);
    IOSurfaceRef surface = image.surface;
    IOSurfaceLock(surface, 0, nullptr);
    for (unsigned p = 0; p < codec.planes; ++p) {
        const bool planar = IOSurfaceGetPlaneCount(surface) != 0;
        auto* base = static_cast<uint8_t*>(planar ? IOSurfaceGetBaseAddressOfPlane(surface, p) : IOSurfaceGetBaseAddress(surface));
        const auto pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, p) : IOSurfaceGetBytesPerRow(surface);
        const bool wide = codec.flags & PIANO_VIDEO_TEN_IN_16;
        const auto samples = codec.elements(p, W) * tex::format_info(codec.raw[p]).bytes / (wide ? 2 : 1);
        for (uint32_t y = 0; y < codec.rows(p, H); ++y)
            for (uint32_t i = 0; i < samples; ++i) {
                const unsigned code = ((i / (p ? 2 : 1)) * 11 + y * 7 + (p ? 1 + (i & 1) : 0) * 61) % 128 + 64;
                if (wide) {
                    const uint16_t v = uint16_t((code * 4 + (i & 3)) << 6);
                    std::memcpy(base + y * pitch + 2 * i, &v, 2);
                } else {
                    base[y * pitch + i] = uint8_t(code);
                }
            }
    }
    IOSurfaceUnlock(surface, 0, nullptr);
    planes(image, codec, false);
    const auto matrix = test.matrix ? test.matrix : tex::video_matrix(tex::VideoStandard::bt601, tex::video_full_range(test.fourcc));
    const auto uniforms = tex::video_uniforms(codec, matrix, tex::chroma_site(test.location ?: ""), W, H);
    const auto companion = image2d(codec.image, W, H);
    draw(codecs, @"video_codec_vs", @"video_decode_fs", companion, image.planes[0], image.planes[1], &uniforms, sizeof uniforms);
    const float size[4]{float(across), float(down), 0, 0};
    std::vector<float> values[2];
    for (unsigned side = 0; side < 2; ++side) {
        auto target = image2d(tex::Format::rgba32_float, across, down);
        draw(probes, @"fill_vs", fragment, target, side ? companion : image.native, nil, size, sizeof size);
        values[side].resize(size_t(across) * down * 4);
        [target getBytes:values[side].data() bytesPerRow:across * 16 fromRegion:MTLRegionMake2D(0, 0, across, down) mipmapLevel:0];
    }
    float worst = 0;
    for (size_t i = 0; i < values[0].size(); ++i) worst = std::max(worst, std::abs(values[0][i] - values[1][i]));
    printf("filter %-34s %ux%u worst %.5f\n", name.c_str(), across, down, worst);
    require(worst <= (codec.ten_bit ? .006f : .012f), "filtering of " + name + " differs from Apple's device");
}

// Software decoders deliver a new CVPixelBuffer for every picture and release
// their producer reference immediately. Exercise both the IOSurface video
// texture and its R8/RG8 plane imports over several frames. The raw-plane draw
// is the same YCbCr companion conversion Direct schedules; reading its actual
// GPU output catches a missing plane, a dead surface and a silent black frame.
void run_software_decoded_frames()
{
    const auto video = *tex::video_codec(*tex::metalKey(500));
    for (const uint32_t fourcc : {uint32_t('420v'), uint32_t('420f'), uint32_t('BGRA')}) {
        for (unsigned frame = 0; frame < 4; ++frame) {
            CVPixelBufferRef pixels = nullptr;
            require(CVPixelBufferCreate(nullptr, W, H, fourcc, (__bridge CFDictionaryRef)@{
                (id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES}, &pixels) == 0,
                    "software-decoded CVPixelBufferCreate");
            IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixels);
            require(surface && IOSurfaceGetAllocSize(surface), "software-decoded IOSurface");
            require(!IOSurfaceLock(surface, 0, nullptr), "lock software-decoded planes");
            const bool planar = IOSurfaceGetPlaneCount(surface) != 0;
            if (fourcc == 'BGRA') {
                auto* base = static_cast<uint8_t*>(planar ? IOSurfaceGetBaseAddressOfPlane(surface, 0)
                                                          : IOSurfaceGetBaseAddress(surface));
                const auto pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, 0) : IOSurfaceGetBytesPerRow(surface);
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x) {
                        auto* bgra = base + y * pitch + 4 * x;
                        bgra[0] = uint8_t(48 + 9 * frame + x % 17);
                        bgra[1] = uint8_t(96 + 7 * frame + y % 13);
                        bgra[2] = uint8_t(144 + 5 * frame + (x + y) % 11);
                        bgra[3] = 255;
                    }
            } else {
                require(IOSurfaceGetPlaneCount(surface) == 2, "NV12 software decode has luma and chroma planes");
                for (unsigned p = 0; p < 2; ++p) {
                    auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(surface, p));
                    const auto pitch = IOSurfaceGetBytesPerRowOfPlane(surface, p);
                    const uint32_t width = video.elements(p, W), rows = video.rows(p, H);
                    for (uint32_t y = 0; y < rows; ++y)
                        for (uint32_t x = 0; x < width * (p ? 2u : 1u); ++x)
                            base[y * pitch + x] = p ? uint8_t((x & 1 ? 150 : 100) + (x & 1 ? -5 : 5) * int(frame))
                                                    : uint8_t(72 + 24 * frame + (x + y) % 19);
                }
            }
            IOSurfaceUnlock(surface, 0, nullptr);

            id<MTLTexture> native, planes[2];
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fourcc == 'BGRA'
                ? MTLPixelFormatBGRA8Unorm : MTLPixelFormat(500) width:W height:H mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead;
            desc.storageMode = MTLStorageModeShared;
            native = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
            require(native, "software-decoded whole-frame texture import");
            if (fourcc != 'BGRA') {
                for (unsigned p = 0; p < 2; ++p) {
                    desc.pixelFormat = p ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm;
                    desc.width = video.elements(p, W);
                    desc.height = video.rows(p, H);
                    planes[p] = [device newTextureWithDescriptor:desc iosurface:surface plane:p];
                    require(planes[p], "software-decoded R8/RG8 plane import");
                }
            }

            // The CVPixelBuffer owner goes away before either draw. The Metal
            // imports must keep the surface and both plane mappings alive.
            CVPixelBufferRelease(pixels);
            pixels = nullptr;
            auto sampled = image2d(tex::Format::rgba32_float, W, H);
            const float size[4]{W, H, 0, 0};
            draw(probes, @"fill_vs", @"nearest_fs", sampled, native, nil, size, sizeof size);
            auto decoded = sampled;
            if (fourcc != 'BGRA') {
                decoded = image2d(tex::Format::rgba32_float, W, H);
                const auto matrix = tex::video_matrix(tex::VideoStandard::bt601, tex::video_full_range(fourcc));
                auto uniforms = tex::video_uniforms(video, matrix, tex::chroma_site(""), W, H);
                draw(codecs, @"video_codec_vs", @"video_decode_fs", decoded, planes[0], planes[1], &uniforms, sizeof uniforms);
            }
            std::vector<float> a(W * H * 4), b(W * H * 4);
            const auto region = MTLRegionMake2D(0, 0, W, H);
            [sampled getBytes:a.data() bytesPerRow:W * 16 fromRegion:region mipmapLevel:0];
            [decoded getBytes:b.data() bytesPerRow:W * 16 fromRegion:region mipmapLevel:0];
            float worst = 0, chroma = 0;
            for (size_t i = 0; i < a.size(); i += 4) {
                const bool visible = a[i] > .01f && a[i + 1] > .01f && a[i + 2] > .01f && a[i + 3] > .99f &&
                                     b[i] > .01f && b[i + 1] > .01f && b[i + 2] > .01f && b[i + 3] > .99f;
                if (!visible)
                    fprintf(stderr, "swdecode fourcc=%08x frame=%u pixel=%zu native=%g,%g,%g,%g decoded=%g,%g,%g,%g\n",
                            fourcc, frame, i / 4, a[i], a[i + 1], a[i + 2], a[i + 3], b[i], b[i + 1], b[i + 2], b[i + 3]);
                require(visible, "software-decoded frame read back black or transparent");
                chroma = std::max(chroma, std::abs(b[i] - b[i + 1]));
                for (unsigned c = 0; c < 4; ++c) worst = std::max(worst, std::abs(a[i + c] - b[i + c]));
            }
            if (fourcc != 'BGRA')
                require(chroma > .02f && worst < .02f, "YCbCr companion ignored chroma or disagrees with the video texture");
            char name[5]{char(fourcc >> 24), char(fourcc >> 16), char(fourcc >> 8), char(fourcc), 0};
            printf("swdecode %-4s frame %u non-black, plane/native worst %.5f\n", name, frame, worst);
        }
    }
}

// A one-plane format without an IOSurface has no matrix: a heap's or an ordinary texture. Apple's GPU and the codec
// read the same bytes, and leave the same bytes under the same clear, draw and blend.
void run_plain(unsigned format)
{
    const auto codec = *tex::video_codec(*tex::metalKey(format));
    const auto uniforms = tex::video_uniforms(codec, 0, {}, W, H);
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(format) width:W height:H mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModeShared;
    auto heapDesc = [MTLHeapDescriptor new];
    heapDesc.storageMode = MTLStorageModeShared;
    const auto place = [device heapTextureSizeAndAlignWithDescriptor:desc];
    heapDesc.size = 2 * (place.size + place.align);
    auto heap = [device newHeapWithDescriptor:heapDesc];
    const auto pitch = codec.elements(0, W) * 4;
    const auto region = MTLRegionMake2D(0, 0, codec.elements(0, W), H);
    for (id<MTLTexture> native in @[[device newTextureWithDescriptor:desc], [heap newTextureWithDescriptor:desc]]) {
        const std::string name = std::to_string(format) + (native.heap ? " in a heap" : " alone");
        require(((NSUInteger (*)(id, SEL))objc_msgSend)(native, sel_registerName("colorSpaceConversionMatrix")) == 0, name + ": no matrix");
        auto raw = image2d(codec.raw[0], codec.elements(0, W), H);
        std::mt19937 random(format);
        std::vector<uint32_t> words(size_t(codec.elements(0, W)) * H);
        for (auto& word : words) word = uint32_t(random()) & (codec.kind == PIANO_VIDEO_WORD ? 0x3fffffffu : ~0u);
        [native replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:words.data() bytesPerRow:pitch];
        // A real draw uses the store swizzle below. An encoder that only loads and stores must leave every
        // word untouched. Read back after each encoder so a later permutation cannot hide the first one.
        for (unsigned i = 0; i < 2; ++i) {
            auto* pass = [MTLRenderPassDescriptor new];
            pass.colorAttachments[0].texture = native;
            pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto commands = [queue commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            require(encoder, name + ": load encoder");
            [encoder endEncoding];
            finish(commands);
            std::vector<uint32_t> stored(words.size());
            [native getBytes:stored.data() bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
            require(stored == words, name + ": idle load/store changed the raw words");
        }
        [raw replaceRegion:region mipmapLevel:0 withBytes:words.data() bytesPerRow:pitch];
        auto companion = image2d(tex::Format::rgba32_float, W, H);
        draw(codecs, @"video_codec_vs", @"video_decode_fs", companion, raw, nil, &uniforms, sizeof uniforms);
        const auto want = texels(native), got = texels(companion);
        float worst = 0;
        for (size_t i = 0; i < want.size(); ++i) worst = std::max(worst, std::abs(want[i] - got[i]));
        // As run(): half a code of interpolated chroma, here with a coefficient of one.
        require(worst < (codec.shift_x ? .0025f : .0006f), name + ": the texels differ from Apple's device");

        const float seed[4]{3, 0, 0, 0};
        auto drawn = image2d(codec.image, W, H);
        draw(probes, @"fill_vs", @"fill_fs", drawn, companion, nil, seed, sizeof seed);
        draw(probes, @"fill_vs", @"fill_fs", native, companion, nil, seed, sizeof seed);
        draw(codecs, @"video_codec_vs", @"video_encode_fs", raw, drawn, nil, &uniforms, sizeof uniforms);
        std::vector<uint32_t> apple(words.size()), ours(words.size());
        [native getBytes:apple.data() bytesPerRow:pitch fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        [raw getBytes:ours.data() bytesPerRow:pitch fromRegion:region mipmapLevel:0];
        const unsigned bits = codec.kind == PIANO_VIDEO_WORD ? 10 : 8;
        int difference = 0;
        for (size_t i = 0; i < ours.size(); ++i)
            for (unsigned shift = 0; shift + bits <= 32; shift += bits)
                difference = std::max(difference, std::abs(int(apple[i] >> shift & ((1u << bits) - 1)) - int(ours[i] >> shift & ((1u << bits) - 1))));
        printf("plain  %-14s texels %.5f, drawn codes %d\n", name.c_str(), worst, difference);
        require(difference <= 1, name + ": a draw leaves other codes than on Apple's device");
    }
}

// PVRTC: Apple's GPU and pvrtc_decode_fs read the same random blocks at every mip level, texel for texel.
void run_pvrtc(unsigned format)
{
    const auto codec = *tex::video_codec(*tex::metalKey(format));
    constexpr uint32_t edge = 64;
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(format) width:edge height:edge mipmapped:YES];
    desc.storageMode = MTLStorageModeShared;
    auto native = [device newTextureWithDescriptor:desc];
    require(native != nil, "Apple's device creates the PVRTC texture");
    NSError* error = nil;
    auto reader = [device newComputePipelineStateWithFunction:[probes newFunctionWithName:@"compare"] error:&error];
    require(reader != nil, error.localizedDescription.UTF8String ?: "compare pipeline");
    std::mt19937_64 random(format);
    unsigned wrong = 0;
    for (uint32_t level = 0; level < native.mipmapLevelCount; ++level) {
        const uint32_t size = edge >> level, width = codec.elements(0, size), height = codec.rows(0, size);
        std::vector<uint64_t> file(size_t(width) * height), rows(file.size());
        for (auto& block : file) block = random();
        for (size_t i = 0; i < rows.size(); ++i) rows[i] = file[tex::pvrtc_block_order(uint32_t(i % width), uint32_t(i / width))];
        const auto region = MTLRegionMake2D(0, 0, size, size);
        [native replaceRegion:region mipmapLevel:level withBytes:file.data() bytesPerRow:0];
        auto blocks = image2d(codec.raw[0], width, height);
        [blocks replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:rows.data() bytesPerRow:width * 8];
        auto* target = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(tex::format_info(codec.image).metal)
                                                                          width:size height:size mipmapped:NO];
        target.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        auto companion = [device newTextureWithDescriptor:target];
        const auto uniforms = tex::video_uniforms(codec, 0, {}, size, size);
        draw(codecs, @"video_codec_vs", @"pvrtc_decode_fs", companion, blocks, nil, &uniforms, sizeof uniforms);
        auto sampled = [companion newTextureViewWithPixelFormat:MTLPixelFormat(tex::format_info(codec.sampled).metal)];
        auto count = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
        *static_cast<uint32_t*>(count.contents) = 0;
        auto commands = [queue commandBuffer];
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:reader];
        [encoder setTexture:native atIndex:0];
        [encoder setTexture:sampled atIndex:1];
        [encoder setBytes:&level length:4 atIndex:0];
        [encoder setBuffer:count offset:0 atIndex:1];
        [encoder dispatchThreads:MTLSizeMake(size, size, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [encoder endEncoding];
        finish(commands);
        wrong += *static_cast<uint32_t*>(count.contents);
    }
    printf("pvrtc  %-14u wrong texels %u\n", format, wrong);
    require(!wrong, "PVRTC " + std::to_string(format) + " differs from Apple's device");
}

// The depth resolve filters: Apple's own resolve and depth_resolve_fs reduce the same samples of a slanted plane. With
// `copied` depth_samples_fs first moves the samples to a texture of `format`, as 16-bit depth beside a stencil does.
void run_depth_resolve(MTLMultisampleDepthResolveFilter filter, MTLPixelFormat format, bool copied)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:W height:H mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> resolved[3] = {[device newTextureWithDescriptor:desc], [device newTextureWithDescriptor:desc],
                                  [device newTextureWithDescriptor:desc]};
    desc.pixelFormat = MTLPixelFormatDepth32Float;
    id<MTLTexture> single = [device newTextureWithDescriptor:desc];
    desc.pixelFormat = format;
    desc.textureType = MTLTextureType2DMultisample;
    desc.sampleCount = 4;
    id<MTLTexture> samples = [device newTextureWithDescriptor:desc];
    desc.pixelFormat = MTLPixelFormatDepth32Float;
    id<MTLTexture> moved = copied ? [device newTextureWithDescriptor:desc] : samples;
    auto* state = [MTLDepthStencilDescriptor new];
    state.depthWriteEnabled = YES;
    id<MTLDepthStencilState> write = [device newDepthStencilStateWithDescriptor:state];
    auto commands = [queue commandBuffer];
    // The plane with Apple's resolve, the copy of its samples, our resolve, its copy into 32 bits and back.
    for (unsigned pass = 0; pass < 5; ++pass) {
        if (pass == 1 && !copied)
            continue;
        auto* p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = [pass ? codecs : probes newFunctionWithName:pass ? @"video_codec_vs" : @"slope_vs"];
        p.fragmentFunction = pass ? [codecs newFunctionWithName:pass == 1 ? @"depth_samples_fs" : pass == 2 ? @"depth_resolve_fs"
                                                                                                     : @"depth_texel_fs"] : nil;
        id<MTLTexture> output = std::array{samples, moved, resolved[1], single, resolved[2]}[pass];
        p.depthAttachmentPixelFormat = output.pixelFormat;
        p.rasterSampleCount = output.sampleCount;
        NSError* error = nil;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:p error:&error];
        require(pipeline != nil, error.localizedDescription.UTF8String ?: "depth pipeline");
        auto* target = [MTLRenderPassDescriptor renderPassDescriptor];
        target.depthAttachment.texture = output;
        target.depthAttachment.loadAction = MTLLoadActionClear;
        target.depthAttachment.storeAction = pass ? MTLStoreActionStore : MTLStoreActionStoreAndMultisampleResolve;
        if (!pass) {
            target.depthAttachment.resolveTexture = resolved[0];
            target.depthAttachment.depthResolveFilter = filter;
        }
        piano_video_codec uniforms{};
        uniforms.plane = uint32_t(filter);
        auto encoder = [commands renderCommandEncoderWithDescriptor:target];
        [encoder setRenderPipelineState:pipeline];
        [encoder setDepthStencilState:write];
        [encoder setFragmentTexture:std::array<id<MTLTexture>, 5>{nil, samples, moved, resolved[1], single}[pass] atIndex:0];
        [encoder setFragmentBytes:&uniforms length:sizeof uniforms atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
    }
    const NSUInteger size = format == MTLPixelFormatDepth16Unorm ? 2 : 4;
    id<MTLBuffer> bytes[3];
    auto blit = [commands blitCommandEncoder];
    for (unsigned i = 0; i < 3; ++i) {
        bytes[i] = [device newBufferWithLength:W * H * size options:MTLResourceStorageModeShared];
        [blit copyFromTexture:resolved[i] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                     toBuffer:bytes[i] destinationOffset:0 destinationBytesPerRow:W * size destinationBytesPerImage:W * H * size];
    }
    [blit endEncoding];
    finish(commands);
    const auto* apple = static_cast<const uint8_t*>(bytes[0].contents);
    require(memcmp(apple, apple + size, size) && memcmp(apple, apple + W * size, size), "the plane is slanted");
    static constexpr const char* names[] = {"sample 0", "min", "max"};
    printf("depth  %-8s %2zu bits%s %s\n", names[filter], size_t(size * 8), copied ? ", copied" : "", memcmp(apple, bytes[1].contents, W * H * size) ? "differs" : "equal");
    require(!memcmp(apple, bytes[1].contents, W * H * size), "depth resolve differs from Apple's filter");
    require(!memcmp(apple, bytes[2].contents, W * H * size), "single-sample depth comes back changed from its 32-bit copy");
}

} // namespace

// Linear colours drawn over a RenderBox surface (523). Apple's GPU takes YCbCr for that pair, which RenderBox never asks of it: there
// the surface is QuartzCore's own. What it must hold is what 542 reads, colours with sRGB's curve: the bytes of an sRGB texture.
void run_render_box_linear()
{
    const auto codec = *tex::video_codec(tex::Format::ycbcr8_444_2p_srgb);
    auto uniforms = tex::video_uniforms(codec, 0, {}, W, H);
    const auto srgb = image2d(tex::Format::bgra8_srgb, W, H), drawn = image2d(codec.image, W, H);
    const float seed[4]{};
    for (id<MTLTexture> target : {srgb, drawn})
        draw(probes, @"fill_vs", @"fill_fs", target, srgb, nil, seed, sizeof seed);
    std::vector<uint8_t> apple(W * H * 4), green(W * H), pair(W * H * 2);
    const id<MTLTexture> raw[]{image2d(codec.raw[0], W, H), image2d(codec.raw[1], W, H)};
    for (unsigned p = 0; p < 2; ++p) {
        uniforms.plane = p;
        draw(codecs, @"video_codec_vs", @"video_encode_fs", raw[p], drawn, nil, &uniforms, sizeof uniforms);
    }
    const auto region = MTLRegionMake2D(0, 0, W, H);
    [srgb getBytes:apple.data() bytesPerRow:W * 4 fromRegion:region mipmapLevel:0];
    [raw[0] getBytes:green.data() bytesPerRow:W fromRegion:region mipmapLevel:0];
    [raw[1] getBytes:pair.data() bytesPerRow:W * 2 fromRegion:region mipmapLevel:0];
    int difference = 0;
    for (size_t i = 0; i < W * H; ++i)
        for (const auto& [ours, theirs] : {std::pair{pair[2 * i], apple[4 * i]}, {green[i], apple[4 * i + 1]}, {pair[2 * i + 1], apple[4 * i + 2]}})
            difference = std::max(difference, std::abs(int(ours) - int(theirs)));
    // Back again for a pass that loads them.
    const auto held = image2d(tex::Format::rgba32_float, W, H);
    draw(codecs, @"video_codec_vs", @"video_decode_fs", held, raw[0], raw[1], &uniforms, sizeof uniforms);
    const auto want = texels(srgb), got = texels(held);
    float worst = 0;
    for (size_t i = 0; i < want.size(); ++i)
        if (i % 4 < 3) worst = std::max(worst, std::abs(want[i] - got[i]));
    printf("RenderBox 523  worst %d code(s), loaded %.5f\n", difference, worst);
    require(difference <= 1, "linear colours on a RenderBox surface are stored in 542's planes");
    require(worst < .0095f, "and loaded from them"); // one code of eight bits at the curve's steepest
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        if (argc != 2 || !device || ![device.name hasPrefix:@"Apple"] || ![device supportsFamily:MTLGPUFamilyApple3]) {
            puts("SKIP: no Apple GPU to compare with");
            return 77;
        }
        queue = [device newCommandQueue];
        NSError* error = nil;
        codecs = [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&error];
        probes = [device newLibraryWithSource:@R"(
            #include <metal_stdlib>
            using namespace metal;
            kernel void read_all(texture2d<float> t [[texture(0)]], device float4* o [[buffer(0)]], uint2 p [[thread_position_in_grid]])
            { o[p.y * t.get_width() + p.x] = t.read(p); }
            kernel void compare(texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]], constant uint& level [[buffer(0)]],
                                device atomic_uint& wrong [[buffer(1)]], uint2 p [[thread_position_in_grid]])
            { if (any(abs(a.read(p, level) - b.read(p)) > 1e-6)) atomic_fetch_add_explicit(&wrong, 1, memory_order_relaxed); }
            vertex float4 slope_vs(uint i [[vertex_id]])
            { const float2 p(i == 1 ? 3 : -1, i == 2 ? 3 : -1); return float4(p, .5 + .19 * p.x + .13 * p.y, 1); }
            vertex float4 fill_vs(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }
            fragment float4 linear_fs(float4 p [[position]], texture2d<float> t [[texture(0)]], constant float4& size [[buffer(0)]])
            { constexpr sampler s(filter::linear); return t.sample(s, p.xy / size.xy); }
            fragment float4 nearest_fs(float4 p [[position]], texture2d<float> t [[texture(0)]], constant float4& size [[buffer(0)]])
            { constexpr sampler s(filter::nearest); return t.sample(s, p.xy / size.xy); }
            // In-gamut colours, smooth enough that neighbours differ on both axes.
            fragment float4 fill_fs(float4 p [[position]], constant float4& seed [[buffer(0)]])
            { float2 t = p.xy / float2(48, 16); return float4(t.x * .9, t.y * .8 + .1, fract(t.x * 3 + seed.x * .1) * .5 + .25, .25 + .5 * t.y); })"
                                      options:nil error:&error];
        try {
            require(codecs && probes, error.localizedDescription.UTF8String ?: "libraries");
            const Case cases[] = {
                {500, '420v', 0}, {500, '420f', 0}, {500, '420v', 7}, {500, '420f', 10}, {500, '420f', 1}, {520, '420v', 7},
                {501, 'yuvs', 0}, {501, 'yuvf', 8}, {521, 'yuvs', 7}, {562, '2vuy', 0}, {562, '2vuy', 9},
                {502, '422v', 0}, {502, '422f', 8}, {503, '444v', 0}, {503, '444f', 6}, {523, '444f', 8},
                {504, 'x44p', 0}, {505, 'x420', 0}, {505, 'xf20', 0}, {505, 'x420', 9}, {525, 'x420', 7}, {506, 'x422', 7},
                {507, 'x444', 0}, {507, 'xf44', 10},
                // Apple's device renders sixteen-bit samples into the packed surfaces, which no decoder reads back.
                {508, 'p420', 0, false}, {509, 'p422', 7, false}, {510, 'p444', 0, false},
                {540, '420f', 0}, {542, '444f', 0},
                {542, '_RB4', 0},
                {550, 'b3a8', 0}, {551, 'b3a8', 0}, {552, 'w40a', 0}, {553, 'w40a', 0}, {554, 'w30r', 0}, {555, 'w30r', 0},
            };
            bool failed = false;
            for (const auto& test : cases) {
                if (getenv("FORMAT") && atoi(getenv("FORMAT")) != int(test.format)) continue;
                try { run(test); }
                catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); failed = true; }
            }
            try { run_render_box_linear(); }
            catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); failed = true; }
            if (!getenv("FORMAT")) {
                try { run_software_decoded_frames(); }
                catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); failed = true; }
            }
            // Every plane layout with every range and matrix it can have, magnified, near its size and minified.
            struct Family { unsigned format; uint32_t video, full; };
            for (const auto& family : {Family{500, '420v', '420f'}, {502, '422v', '422f'}, {503, '444v', '444f'},
                                       {501, 'yuvs', 'yuvf'}, {562, '2vuy', '2vuy'}, {505, 'x420', 'xf20'},
                                       {506, 'x422', 'xf22'}, {507, 'x444', 'xf44'}})
                for (unsigned matrix = 0; matrix <= 10; ++matrix) {
                    if (matrix && matrix < 5) continue;
                    if (getenv("FORMAT") && atoi(getenv("FORMAT")) != int(family.format)) continue;
                    for (const auto fourcc : {family.video, family.full})
                        for (NSString* fragment in @[@"linear_fs", @"nearest_fs"])
                            for (const auto [across, down] : {std::array{2 * W, 2 * H}, {W + 12, H + 8}, {W - 14, H - 4}}) {
                                try { run_filter({family.format, fourcc, matrix}, fragment, across, down); }
                                catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); failed = true; }
                            }
                }
            // Where a decoder says the chroma sits ("DV 4:2:0": a place the GPU does not know), in every subsampled layout.
            for (const auto& [format, fourcc, matrix, encode, unnamed] : {Case{500, '420v', 7}, {500, '420f', 8}, {520, '420v', 7}, {502, '422v', 7},
                     {501, 'yuvs', 7}, {562, '2vuy', 7}, {505, 'x420', 9}, {506, 'x422', 7}, {508, 'p420', 0, false}, {509, 'p422', 7, false}, {540, '420f', 0}})
                for (const char* location : {"Left", "Center", "TopLeft", "Top", "BottomLeft", "Bottom", "DV 4:2:0"}) {
                    if (getenv("FORMAT") && atoi(getenv("FORMAT")) != int(format)) continue;
                    try { run({format, fourcc, matrix, encode, location}); }
                    catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); failed = true; }
                }
            for (const unsigned format : {501u, 562u, 504u}) {
                if (getenv("FORMAT") && unsigned(atoi(getenv("FORMAT"))) != format) continue;
                try { run_plain(format); }
                catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); failed = true; }
            }
            for (unsigned format = 160; format < 168; ++format) {
                if (getenv("FORMAT") && unsigned(atoi(getenv("FORMAT"))) != format) continue;
                try { run_pvrtc(format); }
                catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); failed = true; }
            }
            for (unsigned test = 0; test < 12 && !getenv("FORMAT"); ++test) {
                try { run_depth_resolve(MTLMultisampleDepthResolveFilter(test % 3),
                                        test < 6 ? MTLPixelFormatDepth32Float : MTLPixelFormatDepth16Unorm, test / 3 % 2); }
                catch (const std::exception& e) { fprintf(stderr, "FAIL: %s\n", e.what()); failed = true; }
            }
            if (failed) return 1;
        } catch (const std::exception& e) {
            fprintf(stderr, "FAIL: %s\n", e.what());
            return 1;
        }
        printf("%s: conversions agree\n", device.name.UTF8String);
    }
    return 0;
}
