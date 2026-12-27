/* SPDX-License-Identifier: MIT */
// The Metal blits that Safari's and Chrome's WebGPU encode, byte for byte. The shapes come from WebKit's
// Queue::writeTexture and copyBufferToTexture, from Dawn's CommandBufferMTL.mm and from the Dawn cases that failed on a
// tablet (W-163, W-183, W-184). Expectations are computed here on the CPU. `--apple` runs the same cases on this Mac's
// own device, which is how the expectations are checked; otherwise BUNDLE is opened over the mock kernel connection.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <string>
#include <vector>

#include "DirectBundleHost.hpp"

@interface NSObject (AcceleratorPort)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

namespace {

using Bytes = std::vector<uint8_t>;
constexpr uint8_t sentinel = 0xee;
id<MTLDevice> device;
id<MTLCommandQueue> queue;
unsigned passed, failed;

Bytes noise(size_t count, unsigned seed)
{
    Bytes bytes(count);
    for (size_t i = 0; i < count; ++i)
        bytes[i] = uint8_t((i * 167 + seed * 59 + (i >> 8) * 13 + 1) & 0x7f) | 1; // never 0, never the sentinel
    return bytes;
}
id<MTLBuffer> buffer(size_t length, uint8_t value = sentinel)
{
    id<MTLBuffer> result = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    std::memset(result.contents, value, length);
    return result;
}
id<MTLBuffer> buffer(const Bytes& bytes)
{
    return [device newBufferWithBytes:bytes.data() length:bytes.size() options:MTLResourceStorageModeShared];
}
id<MTLTexture> texture(MTLPixelFormat format, NSUInteger width, NSUInteger height, NSUInteger layers = 1, NSUInteger levels = 1)
{
    auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead;
    d.mipmapLevelCount = levels;
    if (layers > 1) {
        d.textureType = MTLTextureType2DArray;
        d.arrayLength = layers;
    }
    return [device newTextureWithDescriptor:d];
}
// Runs one command buffer of one blit encoder; the error text, empty when it completed.
std::string run(void (^encode)(id<MTLBlitCommandEncoder>))
{
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    encode(blit);
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    return commands.status == MTLCommandBufferStatusCompleted ? "" : commands.error.localizedDescription.UTF8String ?: "failed";
}
void check(const std::string& name, const std::string& error, id<MTLBuffer> got, const Bytes& want)
{
    size_t wrong = 0, first = 0;
    const auto* bytes = static_cast<const uint8_t*>(got.contents);
    for (size_t i = 0; i < want.size(); ++i)
        if (bytes[i] != want[i] && !wrong++)
            first = i;
    if (error.empty() && !wrong) {
        ++passed;
        return;
    }
    ++failed;
    if (!error.empty())
        printf("FAIL %s: %s\n", name.c_str(), error.c_str());
    else
        printf("FAIL %s: %zu bytes wrong, byte %zu is %#x, not %#x\n", name.c_str(), wrong, first, bytes[first], want[first]);
}

// Rows of texels (or blocks) in a buffer.
struct Rows {
    size_t offset, pitch, image, row, rows, layers;
    size_t size() const { return offset + image * (layers - 1) + pitch * (rows - 1) + row; }
    // The bytes of FROM's rows laid out as this one's, among sentinels.
    Bytes from(const Rows& other, const Bytes& bytes, size_t length) const
    {
        Bytes out(length, sentinel);
        for (size_t z = 0; z < layers; ++z)
            for (size_t y = 0; y < rows; ++y)
                std::copy_n(&bytes[other.offset + z * other.image + y * other.pitch], row,
                            &out[offset + z * image + y * pitch]);
        return out;
    }
};

struct Format {
    MTLPixelFormat format;
    const char* name;
    size_t bytes;
};

// Both browsers copy a layer at a time. OPTION is what the client says of the part of a texel it copies.
void roundTrip(const std::string& name, id<MTLTexture> image, NSUInteger level, MTLSize size, const Rows& in, const Rows& out,
               MTLBlitOption option, MTLOrigin origin = MTLOriginMake(0, 0, 0))
{
    const auto bytes = noise(in.size(), unsigned(size.width + in.pitch));
    id<MTLBuffer> source = buffer(bytes), back = buffer(out.size() + 64);
    const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
        for (size_t z = 0; z < in.layers; ++z)
            [blit copyFromBuffer:source sourceOffset:in.offset + z * in.image sourceBytesPerRow:in.pitch sourceBytesPerImage:0
                      sourceSize:size toTexture:image destinationSlice:z destinationLevel:level destinationOrigin:origin options:option];
        for (size_t z = 0; z < out.layers; ++z)
            [blit copyFromTexture:image sourceSlice:z sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:back
                destinationOffset:out.offset + z * out.image destinationBytesPerRow:out.pitch destinationBytesPerImage:0 options:option];
    });
    check(name, error, back, out.from(in, bytes, back.length));
}

// WebKit names the aspect of every depth or stencil copy with a blit option, whatever the format is.
void aspects()
{
    const Format formats[] = {{MTLPixelFormatDepth16Unorm, "depth16unorm", 2}, {MTLPixelFormatDepth32Float, "depth32float", 4},
                              {MTLPixelFormatStencil8, "stencil8", 1}};
    for (const auto& f : formats)
        for (const auto [option, called] : {std::pair{MTLBlitOptionNone, "all"},
                                            std::pair{f.bytes == 1 ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil,
                                                      f.bytes == 1 ? "stencil-only" : "depth-only"}}) {
            const std::string name = std::string("aspect.") + f.name + "." + called;
            const Rows in{16, 256, 256 * 7, 5 * f.bytes, 3, 2}, out{32, 512, 512 * 4, 5 * f.bytes, 3, 2};
            roundTrip(name, texture(f.format, 5, 3, 2), 0, MTLSizeMake(5, 3, 1), in, out, option);
            // An interior region of a mip.
            const Rows part{0, 256, 256 * 2, 3 * f.bytes, 2, 1};
            roundTrip(name + ".mip", texture(f.format, 16, 16, 1, 2), 1, MTLSizeMake(3, 2, 1), part, part, option, MTLOriginMake(4, 5, 0));
        }
    // Each part of a combined texel stays apart from the other.
    id<MTLTexture> both = texture(MTLPixelFormatDepth32Float_Stencil8, 9, 4);
    const Rows depth{0, 256, 1024, 9 * 4, 4, 1}, stencil{0, 256, 1024, 9, 4, 1};
    const auto z = noise(depth.size(), 3), s = noise(stencil.size(), 4);
    id<MTLBuffer> zIn = buffer(z), sIn = buffer(s), zOut = buffer(1024), sOut = buffer(1024);
    const auto size = MTLSizeMake(9, 4, 1);
    const auto at = MTLOriginMake(0, 0, 0);
    const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
        for (const bool first : {true, false}) {
            const auto option = first ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionStencilFromDepthStencil;
            [blit copyFromBuffer:first ? zIn : sIn sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:1024 sourceSize:size
                       toTexture:both destinationSlice:0 destinationLevel:0 destinationOrigin:at options:option];
        }
        [blit copyFromTexture:both sourceSlice:0 sourceLevel:0 sourceOrigin:at sourceSize:size toBuffer:zOut destinationOffset:0
            destinationBytesPerRow:256 destinationBytesPerImage:1024 options:MTLBlitOptionDepthFromDepthStencil];
        [blit copyFromTexture:both sourceSlice:0 sourceLevel:0 sourceOrigin:at sourceSize:size toBuffer:sOut destinationOffset:0
            destinationBytesPerRow:256 destinationBytesPerImage:1024 options:MTLBlitOptionStencilFromDepthStencil];
    });
    check("aspect.depth32float-stencil8.depth", error, zOut, depth.from(depth, z, 1024));
    check("aspect.depth32float-stencil8.stencil", error, sOut, stencil.from(stencil, s, 1024));
}

// Copies and fills to the byte. Dawn fills one byte of a one-byte private buffer in the encoder of a timestamp.
void ranges()
{
    struct Range { size_t from, to, bytes; };
    for (const auto r : {Range{0, 0, 1}, Range{1, 2, 5}, Range{3, 3, 9}, Range{4, 1, 8}, Range{0, 4, 4096}, Range{5, 7, 4099}, Range{8, 16, 64}}) {
        const auto bytes = noise(4200, unsigned(r.bytes));
        id<MTLBuffer> source = buffer(bytes), middle = buffer(4200), last = buffer(4200);
        const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
            [blit copyFromBuffer:source sourceOffset:r.from toBuffer:middle destinationOffset:r.to size:r.bytes];
            [blit copyFromBuffer:middle sourceOffset:0 toBuffer:last destinationOffset:0 size:4200]; // reads what the first wrote
        });
        Bytes want(4200, sentinel);
        std::copy_n(&bytes[r.from], r.bytes, &want[r.to]);
        check("copy." + std::to_string(r.from) + "-" + std::to_string(r.to) + "+" + std::to_string(r.bytes), error, last, want);
    }
    for (const auto r : {NSMakeRange(0, 1), NSMakeRange(1, 1), NSMakeRange(3, 7), NSMakeRange(2, 4094), NSMakeRange(4, 4096), NSMakeRange(4199, 1)}) {
        id<MTLBuffer> filled = buffer(4200), last = buffer(4200);
        const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
            [blit fillBuffer:filled range:r value:0x5a];
            [blit copyFromBuffer:filled sourceOffset:0 toBuffer:last destinationOffset:0 size:4200];
        });
        Bytes want(4200, sentinel);
        std::fill_n(&want[r.location], r.length, 0x5a);
        check("fill." + std::to_string(r.location) + "+" + std::to_string(r.length), error, last, want);
    }
    id<MTLBuffer> mock = [device newBufferWithLength:1 options:MTLResourceStorageModePrivate], out = buffer(4);
    const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
        [blit fillBuffer:mock range:NSMakeRange(0, 1) value:0];
        [blit copyFromBuffer:mock sourceOffset:0 toBuffer:out destinationOffset:1 size:1];
    });
    check("fill.dawn-timestamp-buffer", error, out, {sentinel, 0, sentinel, sentinel});
}

// queue.writeBuffer, then a chain of copies, then the readback: each copy reads what the one before it wrote (W-163).
void chains()
{
    for (const size_t bytes : {4, 8, 12, 16, 48, 64, 144, 192, 4096, 65536}) {
        const auto data = noise(bytes, unsigned(bytes));
        id<MTLBuffer> staging = buffer(data), a = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate],
                      b = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate], out = buffer(bytes + 16);
        const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
            [blit fillBuffer:b range:NSMakeRange(0, bytes) value:0];
            [blit copyFromBuffer:staging sourceOffset:0 toBuffer:a destinationOffset:0 size:bytes];
            [blit copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:bytes];
            [blit copyFromBuffer:b sourceOffset:0 toBuffer:out destinationOffset:0 size:bytes];
        });
        Bytes want = data;
        want.resize(bytes + 16, sentinel);
        check("chain." + std::to_string(bytes), error, out, want);
    }
}

// CopyTests_T2B.PixelRead and Texture1D, TextureFormatTest: an upload and at once the readback of its last texel, or of a
// row with no second one. The CP lost the tail of what it had just stored (W-163).
void texels()
{
    const Format formats[] = {{MTLPixelFormatR8Unorm, "r8", 1}, {MTLPixelFormatRGBA8Unorm, "rgba8", 4}, {MTLPixelFormatRG32Uint, "rg32", 8},
                              {MTLPixelFormatRGBA16Float, "rgba16f", 8}, {MTLPixelFormatRGBA32Uint, "rgba32", 16}};
    for (const auto& f : formats) {
        for (const auto size : {MTLSizeMake(256, 128, 1), MTLSizeMake(259, 127, 1)}) {
            const size_t width = size.width, height = size.height;
            const size_t pitch = (width * f.bytes + 255) & ~size_t(255);
            const auto bytes = noise(pitch * height, unsigned(width));
            for (const auto at : {MTLOriginMake(0, 0, 0), MTLOriginMake(width - 1, 0, 0), MTLOriginMake(0, height - 1, 0),
                                  MTLOriginMake(width - 1, height - 1, 0)}) {
                id<MTLBuffer> source = buffer(bytes), back = buffer(16);
                id<MTLTexture> image = texture(f.format, width, height);
                const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
                    [blit copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pitch * height
                              sourceSize:size toTexture:image destinationSlice:0 destinationLevel:0
                       destinationOrigin:MTLOriginMake(0, 0, 0)];
                    [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:at
                               sourceSize:MTLSizeMake(1, 1, 1) toBuffer:back destinationOffset:0 destinationBytesPerRow:256
                 destinationBytesPerImage:256];
                });
                Bytes want(16, sentinel);
                std::copy_n(&bytes[at.y * pitch + at.x * f.bytes], f.bytes, want.begin());
                check(std::string("texel.") + f.name + "." + std::to_string(at.x) + "," + std::to_string(at.y), error, back, want);
            }
        }
        auto* line = [MTLTextureDescriptor new];
        line.textureType = MTLTextureType1D;
        line.pixelFormat = f.format;
        line.width = 259;
        line.storageMode = MTLStorageModePrivate;
        const size_t row = 259 * f.bytes, pitch = (row + 255) & ~size_t(255);
        const Rows rows{0, pitch, pitch, row, 1, 1};
        roundTrip(std::string("line.") + f.name, [device newTextureWithDescriptor:line], 0, MTLSizeMake(259, 1, 1), rows, rows, MTLBlitOptionNone);
    }
}

// DepthCopyFromBufferTests: 256-byte rows, a row length past Metal's 2^18 which clients split into one copy per row, and the
// same texture written twice. The order-dependent failures of W-183 had these shapes.
void depthRows()
{
    for (int pass = 0; pass < 3; ++pass) {
        const std::string suffix = "." + std::to_string(pass);
        for (const size_t offset : {0, 8, 512}) {
            const Rows rows{offset, 256, 256, 8 * 2, 1, 1}, out{0, 256, 256, 8 * 2, 1, 1};
            roundTrip("depth16.offset" + std::to_string(offset) + suffix, texture(MTLPixelFormatDepth16Unorm, 8, 1), 0,
                      MTLSizeMake(8, 1, 1), rows, out, MTLBlitOptionNone);
        }
        const size_t pitch = (1 << 18) + 256;
        const Rows in{0, pitch, pitch * 2, 4 * 2, 2, 2};
        const auto bytes = noise(in.size(), unsigned(pass));
        id<MTLBuffer> source = buffer(bytes), back = buffer(in.size());
        id<MTLTexture> image = texture(MTLPixelFormatDepth16Unorm, 4, 2, 2);
        const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
            for (size_t z = 0; z < 2; ++z)
                for (size_t y = 0; y < 2; ++y)
                    [blit copyFromBuffer:source sourceOffset:z * in.image + y * pitch sourceBytesPerRow:0 sourceBytesPerImage:0
                              sourceSize:MTLSizeMake(4, 1, 1) toTexture:image destinationSlice:z destinationLevel:0
                       destinationOrigin:MTLOriginMake(0, y, 0)];
            for (size_t z = 0; z < 2; ++z)
                for (size_t y = 0; y < 2; ++y)
                    [blit copyFromTexture:image sourceSlice:z sourceLevel:0 sourceOrigin:MTLOriginMake(0, y, 0)
                               sourceSize:MTLSizeMake(4, 1, 1) toBuffer:back destinationOffset:z * in.image + y * pitch
                   destinationBytesPerRow:0 destinationBytesPerImage:0];
        });
        check("depth16.oversized" + suffix, error, back, in.from(in, bytes, in.size()));
    }
}

// Block formats: a 1x1 texture and mip hold one whole block, and a copy of one block leaves its neighbours alone.
void blocks()
{
    const Format formats[] = {{MTLPixelFormatBC1_RGBA, "bc1", 8}, {MTLPixelFormatBC3_RGBA_sRGB, "bc3-srgb", 16},
                              {MTLPixelFormatBC4_RSnorm, "bc4", 8}, {MTLPixelFormatBC5_RGSnorm, "bc5", 16},
                              {MTLPixelFormatBC6H_RGBFloat, "bc6h", 16}, {MTLPixelFormatBC6H_RGBUfloat, "bc6hu", 16},
                              {MTLPixelFormatBC7_RGBAUnorm, "bc7", 16}};
    for (const auto& f : formats) {
        const Rows one{0, 256, 256, f.bytes, 1, 1};
        roundTrip(std::string("block.") + f.name + ".1x1", texture(f.format, 1, 1), 0, MTLSizeMake(1, 1, 1), one, one, MTLBlitOptionNone);
        id<MTLTexture> image = texture(f.format, 16, 12, 1, 4);
        roundTrip(std::string("block.") + f.name + ".mip2", image, 2, MTLSizeMake(4, 3, 1), one, one, MTLBlitOptionNone);
        const auto whole = noise(256 * 3, 7), patch = noise(f.bytes, 11);
        id<MTLBuffer> all = buffer(whole), block = buffer(patch), back = buffer(256 * 3);
        const auto error = run(^(id<MTLBlitCommandEncoder> blit) {
            [blit copyFromBuffer:all sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:768 sourceSize:MTLSizeMake(16, 12, 1)
                       toTexture:image destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit copyFromBuffer:block sourceOffset:0 sourceBytesPerRow:f.bytes sourceBytesPerImage:f.bytes
                      sourceSize:MTLSizeMake(4, 4, 1) toTexture:image destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(8, 4, 0)];
            [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(16, 12, 1) toBuffer:back destinationOffset:0 destinationBytesPerRow:256
         destinationBytesPerImage:768];
        });
        const Rows rows{0, 256, 768, 4 * f.bytes, 3, 1};
        auto want = rows.from(rows, whole, 768);
        std::copy(patch.begin(), patch.end(), &want[256 + 2 * f.bytes]);
        check(std::string("block.") + f.name + ".neighbours", error, back, want);
    }
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc != 2) {
            fprintf(stderr, "usage: transfers BUNDLE | --apple\n");
            return 2;
        }
        const bool apple = !std::strcmp(argv[1], "--apple");
        if (apple) {
            device = MTLCreateSystemDefaultDevice();
        } else {
            const auto setup = reinterpret_cast<decltype(&dmHostSetup)>(dlsym(RTLD_DEFAULT, "dmHostSetup"));
            NSString* plugin = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
            if (!setup || !setup(DirectHostMode::native, 0, false) || !dlopen(plugin.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW)) {
                fprintf(stderr, "cannot open the bundle over the mock: %s\n", dlerror() ?: "no mock in this process");
                return 2;
            }
            device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:hostService];
        }
        queue = [device newCommandQueue];
        if (!queue) {
            fprintf(stderr, "no Metal device\n");
            return 2;
        }
        aspects();
        ranges();
        chains();
        texels();
        depthRows();
        blocks();
        printf("RESULT transfers %s: %u passed, %u failed\n", device.name.UTF8String, passed, failed);
        return failed ? 1 : 0;
    }
}
