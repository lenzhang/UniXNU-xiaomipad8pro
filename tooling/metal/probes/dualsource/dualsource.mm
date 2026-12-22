/* SPDX-License-Identifier: MIT */
// dualsource: Metal's dual-source blending ([[color(0), index(1)]]) drawn, read back and compared
// with a software reference, in a process of its own. Prints one line per picture that is wrong,
// with the second colour that would explain it, and a summary; exit status 0 means all equal.
//
//   dualsource           every blend x format x sample count x tile mode, the shapes of the second
//                        output, two colour attachments, the missing second output, and the pipeline
//                        Chromium's page renderer (Skia Graphite) makes for a rounded rectangle
//   dualsource -v        also prints the pictures that are right
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace {

using Color = std::array<float, 4>;
struct Cell { Color first, second; };
using Cells = std::array<Cell, 16>;

struct Blend {
    std::string name;
    MTLBlendFactor source, destination, source_alpha, destination_alpha;
    MTLBlendOperation rgb = MTLBlendOperationAdd, alpha = MTLBlendOperationAdd;
};
struct Format { const char* name; MTLPixelFormat format; bool srgb, wide; };

constexpr unsigned kSide = 32, kCell = kSide / 4;

id<MTLDevice> device;
id<MTLLibrary> library;
id<MTLCommandQueue> queue;
bool verbose;
unsigned checks, failures;

void report(bool good, const std::string& name, const std::string& detail = {})
{
    ++checks;
    failures += !good;
    if (!good || verbose)
        printf("%s %s%s%s\n", good ? "ok  " : "FAIL", name.c_str(), detail.empty() ? "" : ": ", detail.c_str());
}

// Metal's blend equation (MTLRenderPipeline.h), on linear values.
Color reference(const Blend& b, const Color& first, const Color& second, const Color& under)
{
    const auto factor = [&](MTLBlendFactor f, unsigned c) {
        switch (f) {
        case MTLBlendFactorZero: return 0.f;
        case MTLBlendFactorOne: return 1.f;
        case MTLBlendFactorSourceAlpha: return first[3];
        case MTLBlendFactorOneMinusSourceAlpha: return 1 - first[3];
        case MTLBlendFactorSource1Color: return second[c];
        case MTLBlendFactorOneMinusSource1Color: return 1 - second[c];
        case MTLBlendFactorSource1Alpha: return second[3];
        case MTLBlendFactorOneMinusSource1Alpha: return 1 - second[3];
        default: abort();
        }
    };
    Color out;
    for (unsigned c = 0; c < 4; ++c) {
        const float s = first[c] * factor(c < 3 ? b.source : b.source_alpha, c);
        const float d = under[c] * factor(c < 3 ? b.destination : b.destination_alpha, c);
        switch (c < 3 ? b.rgb : b.alpha) {
        case MTLBlendOperationAdd: out[c] = s + d; break;
        case MTLBlendOperationSubtract: out[c] = s - d; break;
        case MTLBlendOperationReverseSubtract: out[c] = d - s; break;
        case MTLBlendOperationMin: out[c] = std::min(first[c], under[c]); break;
        case MTLBlendOperationMax: out[c] = std::max(first[c], under[c]); break;
        default: abort();
        }
    }
    return out;
}

float encode(float v) { return v <= .0031308f ? 12.92f * v : 1.055f * std::pow(v, 1 / 2.4f) - .055f; }
float decode(float v) { return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f); }
// What the target holds after `v` is stored, in the values the bytes carry (sRGB stays encoded).
Color stored(const Format& f, Color v)
{
    for (unsigned c = 0; c < 4 && !f.wide; ++c) {
        v[c] = std::clamp(v[c], 0.f, 1.f);
        v[c] = std::round((f.srgb && c < 3 ? encode(v[c]) : v[c]) * 255) / 255;
    }
    return v;
}
Color linear(const Format& f, Color v)
{
    for (unsigned c = 0; c < 3 && f.srgb; ++c)
        v[c] = decode(v[c]);
    return v;
}

id<MTLRenderPipelineState> pipeline(NSString* vertex, NSString* fragment, const std::vector<MTLPixelFormat>& formats,
                                    const std::vector<const Blend*>& blends, NSUInteger samples, NSError** error,
                                    MTLPixelFormat depth = MTLPixelFormatInvalid)
{
    auto* d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:vertex];
    d.fragmentFunction = [library newFunctionWithName:fragment];
    if (!d.vertexFunction || !d.fragmentFunction) {
        printf("FAIL the shader library has no %s or %s\n", vertex.UTF8String, fragment.UTF8String);
        exit(2);
    }
    d.rasterSampleCount = samples;
    d.depthAttachmentPixelFormat = d.stencilAttachmentPixelFormat = depth;
    for (size_t i = 0; i < formats.size(); ++i) {
        auto* c = d.colorAttachments[i];
        c.pixelFormat = formats[i];
        if (const auto* b = blends[i]) {
            c.blendingEnabled = YES;
            c.sourceRGBBlendFactor = b->source;
            c.destinationRGBBlendFactor = b->destination;
            c.sourceAlphaBlendFactor = b->source_alpha;
            c.destinationAlphaBlendFactor = b->destination_alpha;
            c.rgbBlendOperation = b->rgb;
            c.alphaBlendOperation = b->alpha;
        }
    }
    return [device newRenderPipelineStateWithDescriptor:d error:error];
}

id<MTLTexture> texture(MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger samples)
{
    auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
    d.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
    d.sampleCount = samples;
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:d];
}

struct Image {
    id<MTLTexture> target, resolve;
    id<MTLBuffer> bytes;
    MTLPixelFormat format;
    NSUInteger w, h, pitch;

    Image(MTLPixelFormat f, NSUInteger width, NSUInteger height, NSUInteger samples)
        : target(texture(f, width, height, samples)), resolve(samples > 1 ? texture(f, width, height, 1) : nil),
          format(f), w(width), h(height)
    {
        pitch = (w * (format == MTLPixelFormatRGBA16Float ? 8 : 4) + 255) & ~NSUInteger(255);
        bytes = [device newBufferWithLength:pitch * h options:MTLResourceStorageModeShared];
    }
    void attach(MTLRenderPassColorAttachmentDescriptor* a, const Color& clear) const
    {
        a.texture = target;
        a.resolveTexture = resolve;
        a.loadAction = MTLLoadActionClear;
        a.clearColor = MTLClearColorMake(clear[0], clear[1], clear[2], clear[3]);
        a.storeAction = resolve ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
    }
    void read_back(id<MTLBlitCommandEncoder> blit) const
    {
        [blit copyFromTexture:resolve ? resolve : target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(w, h, 1) toBuffer:bytes destinationOffset:0
       destinationBytesPerRow:pitch destinationBytesPerImage:pitch * h];
    }
    Color pixel(NSUInteger x, NSUInteger y) const
    {
        const auto* row = static_cast<const uint8_t*>(bytes.contents) + y * pitch;
        if (format == MTLPixelFormatRGBA16Float) {
            const auto* v = reinterpret_cast<const __fp16*>(row) + 4 * x;
            return {v[0], v[1], v[2], v[3]};
        }
        const auto* v = row + 4 * x;
        return {v[2] / 255.f, v[1] / 255.f, v[0] / 255.f, v[3] / 255.f};
    }
};

bool finish(id<MTLCommandBuffer> commands, const std::vector<const Image*>& images, const std::string& name)
{
    const auto blit = [commands blitCommandEncoder];
    for (const auto* image : images)
        image->read_back(blit);
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status == MTLCommandBufferStatusCompleted)
        return true;
    report(false, name, "command buffer error: " + std::string(commands.error.localizedDescription.UTF8String ?: "?"));
    return false;
}

std::string text(const Color& v)
{
    char s[80];
    snprintf(s, sizeof(s), "(%.4f %.4f %.4f %.4f)", v[0], v[1], v[2], v[3]);
    return s;
}

// The number of wrong pixels; the first one's description goes to `first`.
unsigned compare(const Image& image, float tolerance, const std::function<Color(unsigned, unsigned)>& want,
                 std::string* first = nullptr)
{
    unsigned wrong = 0;
    for (unsigned y = 0; y < image.h; ++y)
        for (unsigned x = 0; x < image.w; ++x) {
            const auto got = image.pixel(x, y), expected = want(x, y);
            bool good = true;
            for (unsigned c = 0; c < 4; ++c)
                good = good && std::abs(got[c] - expected[c]) <= tolerance; // false for a NaN
            if (!good && !wrong++ && first)
                *first = "pixel " + std::to_string(x) + "," + std::to_string(y) + " is " + text(got) +
                         ", expected " + text(expected);
        }
    return wrong;
}

struct Colours {
    Cells base{}, narrow{}, wide{};
    Colours()
    {
        // A grid of eighths; every cell and channel its own. The float target also sees values over 1.
        for (unsigned i = 0; i < 16; ++i)
            for (unsigned c = 0; c < 4; ++c) {
                base[i].first[c] = float((3 * i + 2 * c + 1) % 9) / 8;
                narrow[i].first[c] = float((5 * i + 3 * c) % 9) / 8;
                narrow[i].second[c] = float((7 * i + 5 * c + 2) % 9) / 8;
                base[i].second[c] = 1 - narrow[i].second[c]; // the base does not blend: never read
            }
        wide = narrow;
        wide[3].first = {1.5f, 1.25f, 1, 1};
        wide[6].second = {1.5f, .5f, 1.25f, 1.5f};
    }
};

// One base and one blended draw. `second` is the second colour the function returns for a cell.
void picture(const char* mode, const Format& format, NSUInteger samples, const Blend& blend, NSString* fragment,
             const std::function<Color(const Cell&)>& second)
{
    static const Colours colours;
    const auto& cells = format.wide ? colours.wide : colours.narrow;
    const std::string name = std::string(mode) + " " + format.name + " x" + std::to_string(samples) + " " +
                             fragment.UTF8String + " " + blend.name;
    setenv("PIANO_DIRECT_RENDER_MODE", mode, 1);
    NSError* error = nil;
    const auto opaque = pipeline(@"cell_vs", fragment, {format.format}, {nullptr}, samples, &error);
    const auto blended = opaque ? pipeline(@"cell_vs", fragment, {format.format}, {&blend}, samples, &error) : nil;
    if (!blended)
        return report(false, name, "no pipeline: " + std::string(error.localizedDescription.UTF8String ?: "?"));
    const Image image(format.format, kSide, kSide, samples);
    auto* pass = [MTLRenderPassDescriptor new];
    image.attach(pass.colorAttachments[0], {.9f, .1f, .9f, .1f});
    const auto commands = [queue commandBuffer];
    const auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:opaque];
    [encoder setVertexBytes:&colours.base length:sizeof(Cells) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:16];
    [encoder setRenderPipelineState:blended];
    [encoder setVertexBytes:&cells length:sizeof(Cells) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:16];
    [encoder endEncoding];
    if (!finish(commands, {&image}, name))
        return;

    const auto expected = [&](const std::function<Color(const Cell&)>& other) {
        return [&, other](unsigned x, unsigned y) {
            const unsigned i = y / kCell * 4 + x / kCell;
            const auto under = linear(format, stored(format, colours.base[i].first));
            return stored(format, reference(blend, cells[i].first, other(cells[i]), under));
        };
    };
    const float tolerance = format.wide ? .004f : 2.01f / 255;
    // What a blender that does not get the second colour would draw. Each must differ from the right
    // picture, or this picture proves nothing; a wrong picture that matches one is explained by it.
    struct Guess { const char* name; std::function<Color(const Cell&)> second; };
    const std::array<Guess, 3> guesses{{
        {"the first colour", [](const Cell& c) { return c.first; }},
        {"zero", [](const Cell&) { return Color{}; }},
        {"one", [](const Cell&) { return Color{1, 1, 1, 1}; }}}};
    const auto right = expected(second);
    if (blend.rgb != MTLBlendOperationMin)
        for (const auto& guess : guesses) {
            const auto wrong = expected(guess.second);
            unsigned different = 0;
            for (unsigned i = 0; i < 16; ++i) {
                const auto a = right(i % 4 * kCell, i / 4 * kCell), b = wrong(i % 4 * kCell, i / 4 * kCell);
                bool apart = false;
                for (unsigned c = 0; c < 4; ++c)
                    apart = apart || std::abs(a[c] - b[c]) > 4 * tolerance;
                different += apart;
            }
            if (different < 4)
                return report(false, name, std::string("the picture cannot tell the second colour from ") + guess.name);
        }
    std::string detail;
    const unsigned wrong = compare(image, tolerance, right, &detail);
    if (wrong) {
        detail = std::to_string(wrong) + " of " + std::to_string(kSide * kSide) + " pixels wrong; " + detail;
        for (const auto& guess : guesses)
            if (!compare(image, tolerance, expected(guess.second)))
                detail += std::string("; the blender's second colour is ") + guess.name;
    }
    report(!wrong, name, detail);
}

// Two colour attachments: the second output of attachment 0 must not reach attachment 1.
void two_attachments(const char* mode, const Blend& over, bool own)
{
    static const Colours colours;
    const Format format{"BGRA8Unorm", MTLPixelFormatBGRA8Unorm, false, false};
    const std::string name = std::string(mode) + (own ? " attachment 1 gets [[color(1)]]" : " attachment 1 keeps its contents");
    setenv("PIANO_DIRECT_RENDER_MODE", mode, 1);
    NSError* error = nil;
    const auto state = pipeline(@"cell_vs", own ? @"other_fs" : @"dual_fs", {format.format, format.format},
                                {&over, nullptr}, 1, &error);
    if (!state)
        return report(false, name, "no pipeline: " + std::string(error.localizedDescription.UTF8String ?: "?"));
    const Image zero(format.format, kSide, kSide, 1), one(format.format, kSide, kSide, 1);
    const Color clear{.2f, .4f, .6f, .8f}, other{.8f, .2f, .4f, .6f};
    auto* pass = [MTLRenderPassDescriptor new];
    zero.attach(pass.colorAttachments[0], clear);
    one.attach(pass.colorAttachments[1], other);
    const auto commands = [queue commandBuffer];
    const auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:state];
    [encoder setVertexBytes:&colours.narrow length:sizeof(Cells) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:16];
    [encoder endEncoding];
    if (!finish(commands, {&zero, &one}, name))
        return;
    const auto cell = [&](unsigned x, unsigned y) -> const Cell& { return colours.narrow[y / kCell * 4 + x / kCell]; };
    std::string detail;
    unsigned wrong = compare(zero, 2.01f / 255, [&](unsigned x, unsigned y) {
        return stored(format, reference(over, cell(x, y).first, {}, clear));
    }, &detail);
    wrong += compare(one, 1.01f / 255, [&](unsigned x, unsigned y) {
        const auto& f = cell(x, y).first;
        return stored(format, own ? Color{f[3], f[2], f[1], f[0]} : other);
    }, wrong ? nullptr : &detail);
    report(!wrong, name, detail);
}

// The rule Metal answers with an error. (Several colour attachments with a Source1 factor abort the
// process in Apple's descriptor validation; direct-render-dual-source checks Direct's answer.)
void rule(const Blend& coverage)
{
    NSError* error = nil;
    const auto state = pipeline(@"cell_vs", @"single_fs", {MTLPixelFormatBGRA8Unorm}, {&coverage}, 1, &error);
    const std::string message = error.localizedDescription.UTF8String ?: "";
    report(!state && message.find("index(1)") != std::string::npos, "refused: no second output",
           state ? "a pipeline was made" : message);
}

// Chromium's page renderer: "RP((BGRA8+D24_S8 x4->1).rgba) + CoverBoundsRenderStep[NonAAFill] +
// SolidColor Src AnalyticClip". The fragment function returns colour x coverage and the coverage.
void graphite(const char* mode, const Blend& coverage)
{
    constexpr unsigned W = 512, H = 384; // many tiles
    const std::string name = std::string(mode) + " Skia Graphite's analytic clip, 4 samples";
    setenv("PIANO_DIRECT_RENDER_MODE", mode, 1);
    NSError* error = nil;
    const auto depth = MTLPixelFormatDepth32Float_Stencil8;
    const auto state = pipeline(@"chrome_vs::dawn_entry_point", @"chrome_fs::dawn_entry_point",
                                {MTLPixelFormatBGRA8Unorm}, {&coverage}, 4, &error, depth);
    if (!state)
        return report(false, name, "no pipeline: " + std::string(error.localizedDescription.UTF8String ?: "?"));
    report(pipeline(@"electron_vs::dawn_entry_point", @"electron_fs::dawn_entry_point", {MTLPixelFormatBGRA8Unorm},
                    {&coverage}, 4, &error, depth) != nil, std::string(mode) + " the older Dawn's pipeline");
    const float radius = 40;
    const Color clear{.2f, .4f, .6f, 1}, colour{.75f, .5f, .25f, .75f}, rect{24, 20, 488, 364};
    struct { Color color, rect; std::array<float, 2> radii, pad; Color edges; } uniforms{
        colour, rect, {radius, 1 / radius}, {}, {1, 1, 1, 1}};
    const std::array<float, 15> instance{0, 0, float(W), float(H), .5f, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    struct { Color viewport, copy, rest; } intrinsics{{0, 0, 2.f / W, -2.f / H}, {}, {}};
    const Image image(MTLPixelFormatBGRA8Unorm, W, H, 4);
    auto* pass = [MTLRenderPassDescriptor new];
    image.attach(pass.colorAttachments[0], clear);
    pass.depthAttachment.texture = pass.stencilAttachment.texture = texture(depth, W, H, 4);
    pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionClear;
    const auto commands = [queue commandBuffer];
    const auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:state];
    [encoder setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
    [encoder setVertexBytes:&instance length:sizeof(instance) atIndex:2];
    [encoder setVertexBytes:&intrinsics length:sizeof(intrinsics) atIndex:30];
    [encoder setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:1];
    [encoder setFragmentBytes:&intrinsics length:sizeof(intrinsics) atIndex:30];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1];
    [encoder endEncoding];
    if (!finish(commands, {&image}, name))
        return;
    std::array<unsigned, 3> parts{};
    std::string detail;
    const unsigned wrong = compare(image, 2.01f / 255, [&](unsigned x, unsigned y) {
        const float px = float(x) + .5f, py = float(y) + .5f;
        const float dx = std::max({rect[0] + radius - px, px - (rect[2] - radius), 0.f});
        const float dy = std::max({rect[1] + radius - py, py - (rect[3] - radius), 0.f});
        const float cover = std::clamp(radius - std::hypot(dx, dy), 0.f, 1.f);
        ++parts[cover == 0 ? 0 : cover == 1 ? 2 : 1];
        Color out;
        for (unsigned c = 0; c < 4; ++c)
            out[c] = colour[c] * cover + clear[c] * (1 - cover);
        return out;
    }, &detail);
    report(!wrong && parts[1] > 100, name, std::to_string(parts[2]) + " pixels inside, " + std::to_string(parts[1]) +
           " on the soft edge, " + std::to_string(parts[0]) + " outside; " + std::to_string(wrong) + " wrong" +
           (wrong ? "; " + detail : ""));
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        verbose = argc > 1 && !strcmp(argv[1], "-v");
        device = MTLCreateSystemDefaultDevice();
        if (!device)
            return puts("FAIL no Metal device"), 2;
        unsigned long size = 0;
        const auto* bytes = getsectiondata(&_mh_execute_header, "__DATA", "__metallib", &size);
        NSError* error = nil;
        library = [device newLibraryWithData:dispatch_data_create(bytes, size, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT)
                                       error:&error];
        if (!library)
            return printf("FAIL the shader library: %s\n", error.localizedDescription.UTF8String), 2;
        queue = [device newCommandQueue];
        printf("dualsource on %s\n", device.name.UTF8String);

        const auto Zero = MTLBlendFactorZero, One = MTLBlendFactorOne, SA = MTLBlendFactorSourceAlpha,
                   OMSA = MTLBlendFactorOneMinusSourceAlpha, S1C = MTLBlendFactorSource1Color,
                   OMS1C = MTLBlendFactorOneMinusSource1Color, S1A = MTLBlendFactorSource1Alpha,
                   OMS1A = MTLBlendFactorOneMinusSource1Alpha;
        const std::array<std::pair<const char*, MTLBlendFactor>, 4> factors{{
            {"Source1Color", S1C}, {"OneMinusSource1Color", OMS1C}, {"Source1Alpha", S1A}, {"OneMinusSource1Alpha", OMS1A}}};
        std::vector<Blend> blends;
        for (const auto& [name, factor] : factors) {
            blends.push_back({std::string("source ") + name, factor, OMSA, factor, Zero});
            blends.push_back({std::string("destination ") + name, SA, factor, Zero, factor});
        }
        const Blend coverage{"coverage (Skia Src)", One, OMS1C, One, OMS1A}, over{"over", One, OMSA, One, OMSA};
        blends.push_back(coverage);
        blends.push_back({"alpha only", One, Zero, S1C, OMS1C});
        blends.push_back({"colour only", S1C, OMS1C, One, Zero});
        blends.push_back({"subtract, alpha reversed", S1A, S1C, S1A, S1C, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract});
        blends.push_back({"min, alpha max", S1A, S1C, S1A, S1C, MTLBlendOperationMin, MTLBlendOperationMax});
        const std::array<Format, 3> formats{{{"BGRA8Unorm", MTLPixelFormatBGRA8Unorm, false, false},
            {"BGRA8Unorm_sRGB", MTLPixelFormatBGRA8Unorm_sRGB, true, false},
            {"RGBA16Float", MTLPixelFormatRGBA16Float, false, true}}};
        const auto own = [](const Cell& c) { return c.second; };
        const auto constant = [](const Cell&) { return Color{.25f, .5f, .75f, 1}; };
        for (const auto* mode : {"sysmem", "gmem"})
            @autoreleasepool {
                for (const auto& format : formats)
                    for (const NSUInteger samples : {1, 4})
                        for (const auto& blend : blends)
                            picture(mode, format, samples, blend, @"dual_fs", own);
                for (const auto& blend : {blends[1], coverage}) {
                    picture(mode, formats[0], 1, blend, @"half_fs", own);
                    picture(mode, formats[0], 1, blend, @"constant_fs", constant);
                    picture(mode, formats[0], 1, blend, @"other_fs", own); // its [[color(1)]] goes nowhere
                }
                two_attachments(mode, over, false);
                two_attachments(mode, over, true);
                graphite(mode, coverage);
            }
        rule(coverage);
        printf("%s dualsource: %u checks, %u failed\n", failures ? "FAIL" : "PASS", checks, failures);
        return failures ? 1 : 0;
    }
}
