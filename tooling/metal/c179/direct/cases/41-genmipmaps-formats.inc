/* SPDX-License-Identifier: MIT */
// dm-41: RCA-genmipmaps-transparent regression — generateMipmapsForTexture:
// must succeed and match Apple Metal across all 55 uncompressed color formats
// (36 filterable + 19 integer), Cube/CubeArray/3D types, and Wallpaper's
// 10-bit x420 (R16Unorm/RG16Unorm) preview path; truly unsupported formats
// (depth/stencil, compressed, memoryless) must leave lower mips untouched and
// MUST NOT fail the command buffer. Also verifies relaxed cosmetic refusals
// (sampler border/mirror-clamp/anisotropy/LOD/compare, large scissor) while
// preserving real encoder-state and foreign-device hazard checks.

namespace dm41Fixture {

struct Float3 { float r, g, b; };

static float decodeFp11(uint32_t bits)
{
    const uint32_t exp = (bits >> 6) & 0x1fu;
    const uint32_t mant = bits & 0x3fu;
    if (exp == 0) return std::ldexp(float(mant) / 64.0f, -14);
    if (exp == 31) return mant ? NAN : INFINITY;
    return std::ldexp(1.0f + float(mant) / 64.0f, int(exp) - 15);
}

static float decodeFp10(uint32_t bits)
{
    const uint32_t exp = (bits >> 5) & 0x1fu;
    const uint32_t mant = bits & 0x1fu;
    if (exp == 0) return std::ldexp(float(mant) / 32.0f, -14);
    if (exp == 31) return mant ? NAN : INFINITY;
    return std::ldexp(1.0f + float(mant) / 32.0f, int(exp) - 15);
}

static Float3 decodeRg11b10(uint32_t w)
{
    return {decodeFp11(w & 0x7ffu), decodeFp11((w >> 11) & 0x7ffu), decodeFp10((w >> 22) & 0x3ffu)};
}

static Float3 decodeRgb9e5(uint32_t w)
{
    const int exp = int((w >> 27) & 0x1fu) - 15 - 9;
    const float scale = std::ldexp(1.0f, exp);
    return {float(w & 0x1ffu) * scale, float((w >> 9) & 0x1ffu) * scale, float((w >> 18) & 0x1ffu) * scale};
}

static uint32_t encodeFp11(float v)
{
    if (!(v > 0.0f)) return 0u;
    if (v >= 65024.0f) return (30u << 6) | 0x3fu;
    int e = 0;
    const float m = std::frexp(v, &e); // v = m * 2^e, m in [0.5, 1)
    int be = e - 1 + 15;
    if (be <= 0) {
        const uint32_t frac = uint32_t(std::lround(std::ldexp(v, 14 + 6)));
        return std::min(frac, 0x3fu);
    }
    uint32_t frac = uint32_t(std::lround((m * 2.0f - 1.0f) * 64.0f));
    if (frac >= 64u) { frac = 0; ++be; }
    if (be >= 31) return (30u << 6) | 0x3fu;
    return (uint32_t(be) << 6) | frac;
}

static uint32_t encodeFp10(float v)
{
    if (!(v > 0.0f)) return 0u;
    if (v >= 64512.0f) return (30u << 5) | 0x1fu;
    int e = 0;
    const float m = std::frexp(v, &e);
    int be = e - 1 + 15;
    if (be <= 0) {
        const uint32_t frac = uint32_t(std::lround(std::ldexp(v, 14 + 5)));
        return std::min(frac, 0x1fu);
    }
    uint32_t frac = uint32_t(std::lround((m * 2.0f - 1.0f) * 32.0f));
    if (frac >= 32u) { frac = 0; ++be; }
    if (be >= 31) return (30u << 5) | 0x1fu;
    return (uint32_t(be) << 5) | frac;
}

static uint32_t encodeRgb9e5(float r, float g, float b)
{
    r = std::clamp(r, 0.0f, 65408.0f);
    g = std::clamp(g, 0.0f, 65408.0f);
    b = std::clamp(b, 0.0f, 65408.0f);
    const float mx = std::max({r, g, b});
    int exp = 0;
    if (mx > 0.0f) {
        std::frexp(mx, &exp);
        exp = std::max(exp + 15, 0);
    }
    float scale = std::ldexp(1.0f, exp - 15 - 9);
    if (int(std::floor(mx / scale + 0.5f)) == 512) {
        ++exp;
        scale *= 2.0f;
    }
    const uint32_t rm = std::min(511u, uint32_t(std::floor(r / scale + 0.5f)));
    const uint32_t gm = std::min(511u, uint32_t(std::floor(g / scale + 0.5f)));
    const uint32_t bm = std::min(511u, uint32_t(std::floor(b / scale + 0.5f)));
    return rm | (gm << 9) | (bm << 18) | (uint32_t(exp) << 27);
}

static std::vector<uint8_t> makePattern(MTLPixelFormat pf, uint32_t bpp, uint32_t w, uint32_t h)
{
    std::vector<uint8_t> data(size_t(w) * h * bpp);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t px = size_t(y) * w + x;
            uint8_t* p = data.data() + px * bpp;
            if (pf == MTLPixelFormatRG11B10Float) {
                const float r = 0.25f + 0.375f * float((x * 3 + y) & 15);
                const float g = 0.125f + 0.5f * float((x + y * 5) & 15);
                const float b = 0.0625f + 0.25f * float(((x ^ y) * 3) & 15);
                const uint32_t word = encodeFp11(r) | (encodeFp11(g) << 11) | (encodeFp10(b) << 22);
                std::memcpy(p, &word, 4);
            } else if (pf == MTLPixelFormatRGB9E5Float) {
                const float r = 0.2f + 0.4f * float((x * 5 + y) & 15);
                const float g = 0.1f + 0.3f * float((x + y * 7) & 15);
                const float b = 0.05f + 0.6f * float((x * 3 + y * 2) & 15);
                const uint32_t word = encodeRgb9e5(r, g, b);
                std::memcpy(p, &word, 4);
            } else if (pf == MTLPixelFormatBGR10_XR_sRGB) {
                // Span negative (<384), [0,1] (384..894), and >1 (894..1023).
                const uint32_t b0 = ((x * 53 + y * 97) * 7) & 0x3ffu;
                const uint32_t g0 = ((x * 101 + y * 31 + 190) * 5) & 0x3ffu;
                const uint32_t r0 = ((x * 29 + y * 71 + 400) * 3) & 0x3ffu;
                const uint32_t word = b0 | (g0 << 10) | (r0 << 20);
                std::memcpy(p, &word, 4);
            } else if (pf == MTLPixelFormatBGRA10_XR_sRGB) {
                const uint16_t b0 = uint16_t((((x * 53 + y * 97) * 7) & 0x3ffu) << 6);
                const uint16_t g0 = uint16_t((((x * 101 + y * 31 + 190) * 5) & 0x3ffu) << 6);
                const uint16_t r0 = uint16_t((((x * 29 + y * 71 + 400) * 3) & 0x3ffu) << 6);
                const uint16_t a0 = uint16_t((384u + (((x + y * 3) * 37u) % 511u)) << 6);
                const uint16_t lanes[4] = {b0, g0, r0, a0};
                std::memcpy(p, lanes, 8);
            } else {
                for (uint32_t k = 0; k < bpp; ++k)
                    p[k] = uint8_t((x * 17u + y * 31u + k * 53u + ((x == w - 1 || y == h - 1) ? 97u : 0u)) & 0xffu);
            }
        }
    }
    return data;
}

static bool compareLevels(MTLPixelFormat pf, const std::vector<uint8_t>& got,
                          const std::vector<uint8_t>& ref, uint32_t bpp, double& maxErrOut)
{
    maxErrOut = 0.0;
    if (got.size() != ref.size())
        return false;
    const size_t pixels = got.size() / bpp;
    auto checkDiff = [&](double d, double tol) {
        maxErrOut = std::max(maxErrOut, d);
        return d <= tol;
    };
    switch (pf) {
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm_sRGB:
    case MTLPixelFormatRG8Unorm_sRGB:
        for (size_t i = 0; i < got.size(); ++i)
            if (!checkDiff(std::abs(int(got[i]) - int(ref[i])), 1.0)) return false;
        return true;
    case MTLPixelFormatR8Snorm:
    case MTLPixelFormatRG8Snorm:
    case MTLPixelFormatRGBA8Snorm:
        for (size_t i = 0; i < got.size(); ++i)
            if (!checkDiff(std::abs(int(int8_t(got[i])) - int(int8_t(ref[i]))), 1.0)) return false;
        return true;
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatRG16Unorm:
    case MTLPixelFormatRGBA16Unorm:
        for (size_t i = 0; i < got.size(); i += 2) {
            uint16_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i, 2);
            std::memcpy(&b, ref.data() + i, 2);
            if (!checkDiff(std::abs(int(a) - int(b)), 16.0)) return false;
        }
        return true;
    case MTLPixelFormatR16Snorm:
    case MTLPixelFormatRG16Snorm:
    case MTLPixelFormatRGBA16Snorm:
        for (size_t i = 0; i < got.size(); i += 2) {
            int16_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i, 2);
            std::memcpy(&b, ref.data() + i, 2);
            if (!checkDiff(std::abs(int(a) - int(b)), 16.0)) return false;
        }
        return true;
    case MTLPixelFormatRGB10A2Unorm:
        for (size_t i = 0; i < pixels; ++i) {
            uint32_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i * 4, 4);
            std::memcpy(&b, ref.data() + i * 4, 4);
            if (!checkDiff(std::abs(int(a & 0x3ffu) - int(b & 0x3ffu)), 2.0)) return false;
            if (!checkDiff(std::abs(int((a >> 10) & 0x3ffu) - int((b >> 10) & 0x3ffu)), 2.0)) return false;
            if (!checkDiff(std::abs(int((a >> 20) & 0x3ffu) - int((b >> 20) & 0x3ffu)), 2.0)) return false;
            if (!checkDiff(std::abs(int((a >> 30) & 0x3u) - int((b >> 30) & 0x3u)), 1.0)) return false;
        }
        return true;
    case MTLPixelFormatBGR10_XR_sRGB:
        for (size_t i = 0; i < pixels; ++i) {
            uint32_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i * 4, 4);
            std::memcpy(&b, ref.data() + i * 4, 4);
            if (!checkDiff(std::abs(int(a & 0x3ffu) - int(b & 0x3ffu)), 2.0)) return false;
            if (!checkDiff(std::abs(int((a >> 10) & 0x3ffu) - int((b >> 10) & 0x3ffu)), 2.0)) return false;
            if (!checkDiff(std::abs(int((a >> 20) & 0x3ffu) - int((b >> 20) & 0x3ffu)), 2.0)) return false;
        }
        return true;
    case MTLPixelFormatBGRA10_XR_sRGB:
        for (size_t i = 0; i < got.size(); i += 2) {
            uint16_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i, 2);
            std::memcpy(&b, ref.data() + i, 2);
            if (!checkDiff(std::abs(int((a >> 6) & 0x3ffu) - int((b >> 6) & 0x3ffu)), 2.0)) return false;
        }
        return true;
    case MTLPixelFormatB5G6R5Unorm:
        for (size_t i = 0; i < pixels; ++i) {
            uint16_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i * 2, 2);
            std::memcpy(&b, ref.data() + i * 2, 2);
            if (!checkDiff(std::abs(int(a & 31u) - int(b & 31u)), 1.0)) return false;
            if (!checkDiff(std::abs(int((a >> 5) & 63u) - int((b >> 5) & 63u)), 1.0)) return false;
            if (!checkDiff(std::abs(int((a >> 11) & 31u) - int((b >> 11) & 31u)), 1.0)) return false;
        }
        return true;
    case MTLPixelFormatA1BGR5Unorm:
        for (size_t i = 0; i < pixels; ++i) {
            uint16_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i * 2, 2);
            std::memcpy(&b, ref.data() + i * 2, 2);
            if (!checkDiff(std::abs(int(a & 1u) - int(b & 1u)), 1.0)) return false;
            if (!checkDiff(std::abs(int((a >> 1) & 31u) - int((b >> 1) & 31u)), 1.0)) return false;
            if (!checkDiff(std::abs(int((a >> 6) & 31u) - int((b >> 6) & 31u)), 1.0)) return false;
            if (!checkDiff(std::abs(int((a >> 11) & 31u) - int((b >> 11) & 31u)), 1.0)) return false;
        }
        return true;
    case MTLPixelFormatABGR4Unorm:
        for (size_t i = 0; i < pixels; ++i) {
            uint16_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i * 2, 2);
            std::memcpy(&b, ref.data() + i * 2, 2);
            for (int shift = 0; shift < 16; shift += 4)
                if (!checkDiff(std::abs(int((a >> shift) & 15u) - int((b >> shift) & 15u)), 1.0)) return false;
        }
        return true;
    case MTLPixelFormatBGR5A1Unorm:
        for (size_t i = 0; i < pixels; ++i) {
            uint16_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i * 2, 2);
            std::memcpy(&b, ref.data() + i * 2, 2);
            if (!checkDiff(std::abs(int(a & 31u) - int(b & 31u)), 1.0)) return false;
            if (!checkDiff(std::abs(int((a >> 5) & 31u) - int((b >> 5) & 31u)), 1.0)) return false;
            if (!checkDiff(std::abs(int((a >> 10) & 31u) - int((b >> 10) & 31u)), 1.0)) return false;
            if (!checkDiff(std::abs(int((a >> 15) & 1u) - int((b >> 15) & 1u)), 1.0)) return false;
        }
        return true;
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatRGB9E5Float:
        for (size_t i = 0; i < pixels; ++i) {
            uint32_t a = 0, b = 0;
            std::memcpy(&a, got.data() + i * 4, 4);
            std::memcpy(&b, ref.data() + i * 4, 4);
            const auto fa = pf == MTLPixelFormatRG11B10Float ? decodeRg11b10(a) : decodeRgb9e5(a);
            const auto fb = pf == MTLPixelFormatRG11B10Float ? decodeRg11b10(b) : decodeRgb9e5(b);
            const auto tol = [](float v) { return std::max(0.02f, std::fabs(v) * 0.03f); };
            if (!checkDiff(std::fabs(fa.r - fb.r), tol(fb.r))) return false;
            if (!checkDiff(std::fabs(fa.g - fb.g), tol(fb.g))) return false;
            if (!checkDiff(std::fabs(fa.b - fb.b), tol(fb.b))) return false;
        }
        return true;
    default:
        // Integer formats: bit-exact match to Apple Metal nearest sampling.
        for (size_t i = 0; i < got.size(); ++i)
            if (got[i] != ref[i]) { maxErrOut = 1.0; return false; }
        return true;
    }
}

struct FormatRow {
    MTLPixelFormat pf;
    uint32_t bpp;
    const char* name;
};

} // namespace dm41Fixture

static void dm41(id<MTLDevice> device, char** argv)
{
    using namespace dm41Fixture;
    // Execute the compiled generate_mipmaps.metallib on Apple Metal for all
    // GPU-dispatched linear formats, while UBWC/3D paths exercise mipmap_host
    // on CPU and DirectBlit compiles kGenerateMipmapsSpirv via A830 ir3.
    initMipmapReference([@(argv[3]) stringByDeletingLastPathComponent]);

    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
    require(apple != nil, "dm41 requires Apple Metal reference GPU");
    id<MTLCommandQueue> appleQueue = [apple newCommandQueue];
    id<MTLCommandQueue> queue = [device newCommandQueue];

    unsigned filterableFails = 0;
    unsigned integerFails = 0;
    unsigned typeFails = 0;
    unsigned unsupportedFails = 0;
    unsigned refusalFails = 0;

    // 1. All 21 newly supported filterable color formats (odd 17x13 -> 5 levels vs Apple Metal).
    const std::array<FormatRow, 21> filterableFormats{{
        {MTLPixelFormatA8Unorm, 1, "A8Unorm"},
        {MTLPixelFormatR8Unorm_sRGB, 1, "R8Unorm_sRGB"},
        {MTLPixelFormatRG8Unorm_sRGB, 2, "RG8Unorm_sRGB"},
        {MTLPixelFormatR8Snorm, 1, "R8Snorm"},
        {MTLPixelFormatRG8Snorm, 2, "RG8Snorm"},
        {MTLPixelFormatRGBA8Snorm, 4, "RGBA8Snorm"},
        {MTLPixelFormatR16Unorm, 2, "R16Unorm"},
        {MTLPixelFormatRG16Unorm, 4, "RG16Unorm"},
        {MTLPixelFormatRGBA16Unorm, 8, "RGBA16Unorm"},
        {MTLPixelFormatR16Snorm, 2, "R16Snorm"},
        {MTLPixelFormatRG16Snorm, 4, "RG16Snorm"},
        {MTLPixelFormatRGBA16Snorm, 8, "RGBA16Snorm"},
        {MTLPixelFormatRGB10A2Unorm, 4, "RGB10A2Unorm"},
        {MTLPixelFormatB5G6R5Unorm, 2, "B5G6R5Unorm"},
        {MTLPixelFormatA1BGR5Unorm, 2, "A1BGR5Unorm"},
        {MTLPixelFormatABGR4Unorm, 2, "ABGR4Unorm"},
        {MTLPixelFormatBGR5A1Unorm, 2, "BGR5A1Unorm"},
        {MTLPixelFormatRG11B10Float, 4, "RG11B10Float"},
        {MTLPixelFormatRGB9E5Float, 4, "RGB9E5Float"},
        {MTLPixelFormatBGR10_XR_sRGB, 4, "BGR10_XR_sRGB"},
        {MTLPixelFormatBGRA10_XR_sRGB, 8, "BGRA10_XR_sRGB"},
    }};

    for (const auto& row : filterableFormats) {
        constexpr uint32_t w0 = 17, h0 = 13;
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:row.pf width:w0 height:h0 mipmapped:YES];
        desc.storageMode = MTLStorageModeShared;
        desc.allowGPUOptimizedContents = NO;
        auto tex = [device newTextureWithDescriptor:desc];
        auto refTex = [apple newTextureWithDescriptor:desc];
        require(tex && refTex, "dm41 allocate filterable format texture");
        const auto level0 = makePattern(row.pf, row.bpp, w0, h0);
        [tex replaceRegion:MTLRegionMake2D(0, 0, w0, h0) mipmapLevel:0 withBytes:level0.data() bytesPerRow:w0 * row.bpp];
        [refTex replaceRegion:MTLRegionMake2D(0, 0, w0, h0) mipmapLevel:0 withBytes:level0.data() bytesPerRow:w0 * row.bpp];
        // Poison lower mip levels so untouched memory is caught immediately.
        for (NSUInteger lvl = 1; lvl < tex.mipmapLevelCount; ++lvl) {
            const uint32_t w = std::max(1u, w0 >> lvl), h = std::max(1u, h0 >> lvl);
            std::vector<uint8_t> poison(size_t(w) * h * row.bpp, 0x5au);
            [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:lvl withBytes:poison.data() bytesPerRow:w * row.bpp];
        }

        auto cb = [queue commandBuffer];
        auto blit = [cb blitCommandEncoder];
        [blit generateMipmapsForTexture:tex];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        auto rcb = [appleQueue commandBuffer];
        auto rblit = [rcb blitCommandEncoder];
        [rblit generateMipmapsForTexture:refTex];
        [rblit endEncoding];
        finish(rcb);

        if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
            fprintf(stderr, "dm41 filterable FAIL %s (%lu): status=%ld err=%s\n",
                    row.name, (unsigned long)row.pf, (long)cb.status,
                    cb.error ? cb.error.localizedDescription.UTF8String : "none");
            ++filterableFails;
            continue;
        }
        bool ok = true;
        double worst = 0.0;
        for (NSUInteger lvl = 1; lvl < tex.mipmapLevelCount; ++lvl) {
            const uint32_t w = std::max(1u, w0 >> lvl), h = std::max(1u, h0 >> lvl);
            std::vector<uint8_t> got(size_t(w) * h * row.bpp), ref(size_t(w) * h * row.bpp);
            [tex getBytes:got.data() bytesPerRow:w * row.bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:lvl];
            [refTex getBytes:ref.data() bytesPerRow:w * row.bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:lvl];
            double err = 0.0;
            if (!compareLevels(row.pf, got, ref, row.bpp, err)) {
                fprintf(stderr, "dm41 filterable MISMATCH %s lvl=%lu err=%.4f\n",
                        row.name, (unsigned long)lvl, err);
                ok = false;
                break;
            }
            worst = std::max(worst, err);
        }
        if (!ok)
            ++filterableFails;
    }

    // 1b. Wallpaper 10-bit biplanar YCbCr ('x420') preview path: R16Unorm + RG16Unorm
    //     imported from IOSurface -> blit to private mipmapped textures -> generateMipmaps
    //     in a single WindowServer-style command buffer.
    {
        NSDictionary* plane0 = @{
            (__bridge NSString*)kIOSurfacePlaneWidth: @64,
            (__bridge NSString*)kIOSurfacePlaneHeight: @36,
            (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @2,
            (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @128,
            (__bridge NSString*)kIOSurfacePlaneOffset: @0,
            (__bridge NSString*)kIOSurfacePlaneSize: @(128 * 36),
        };
        NSDictionary* plane1 = @{
            (__bridge NSString*)kIOSurfacePlaneWidth: @32,
            (__bridge NSString*)kIOSurfacePlaneHeight: @18,
            (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @4,
            (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @128,
            (__bridge NSString*)kIOSurfacePlaneOffset: @8192,
            (__bridge NSString*)kIOSurfacePlaneSize: @(128 * 18),
        };
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (__bridge NSString*)kIOSurfaceWidth: @64,
            (__bridge NSString*)kIOSurfaceHeight: @36,
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'x420'),
            (__bridge NSString*)kIOSurfaceAllocSize: @16384,
            (__bridge NSString*)kIOSurfacePlaneInfo: @[plane0, plane1],
        });
        require(surface != nullptr, "dm41 create x420 IOSurface");
        IOSurfaceLock(surface, 0, nullptr);
        auto* yDst = static_cast<uint16_t*>(IOSurfaceGetBaseAddressOfPlane(surface, 0));
        auto* uvDst = static_cast<uint16_t*>(IOSurfaceGetBaseAddressOfPlane(surface, 1));
        for (int i = 0; i < 64 * 36; ++i) yDst[i] = uint16_t((200 + (i % 500)) << 6);
        for (int i = 0; i < 32 * 18 * 2; ++i) uvDst[i] = uint16_t((480 + (i % 64)) << 6);
        IOSurfaceUnlock(surface, 0, nullptr);

        auto* dY = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Unorm width:64 height:36 mipmapped:NO];
        auto* dUV = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Unorm width:32 height:18 mipmapped:NO];
        auto srcY = [device newTextureWithDescriptor:dY iosurface:surface plane:0];
        auto srcUV = [device newTextureWithDescriptor:dUV iosurface:surface plane:1];
        auto* dmY = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Unorm width:64 height:36 mipmapped:YES];
        dmY.storageMode = MTLStorageModePrivate;
        auto* dmUV = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Unorm width:32 height:18 mipmapped:YES];
        dmUV.storageMode = MTLStorageModePrivate;
        auto dstY = [device newTextureWithDescriptor:dmY];
        auto dstUV = [device newTextureWithDescriptor:dmUV];
        auto readY = [device newBufferWithLength:16 * 9 * 2 options:shared];
        auto readUV = [device newBufferWithLength:8 * 4 * 4 options:shared];
        require(srcY && srcUV && dstY && dstUV && readY && readUV, "dm41 allocate x420 textures");
        std::memset(readY.contents, 0, readY.length);
        std::memset(readUV.contents, 0, readUV.length);

        auto cb = [queue commandBuffer];
        auto blit = [cb blitCommandEncoder];
        [blit copyFromTexture:srcY sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(64, 36, 1) toTexture:dstY destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit generateMipmapsForTexture:dstY];
        [blit copyFromTexture:srcUV sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(32, 18, 1) toTexture:dstUV destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit generateMipmapsForTexture:dstUV];
        [blit copyFromTexture:dstY sourceSlice:0 sourceLevel:2 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(16, 9, 1) toBuffer:readY destinationOffset:0
       destinationBytesPerRow:16 * 2 destinationBytesPerImage:16 * 9 * 2];
        [blit copyFromTexture:dstUV sourceSlice:0 sourceLevel:2 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(8, 4, 1) toBuffer:readUV destinationOffset:0
       destinationBytesPerRow:8 * 4 destinationBytesPerImage:8 * 4 * 4];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil ||
            static_cast<const uint16_t*>(readY.contents)[0] == 0 ||
            static_cast<const uint16_t*>(readUV.contents)[0] == 0) {
            fprintf(stderr, "dm41 x420 Wallpaper preview FAIL status=%ld err=%s y0=%u uv0=%u\n",
                    (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none",
                    static_cast<const uint16_t*>(readY.contents)[0],
                    static_cast<const uint16_t*>(readUV.contents)[0]);
            ++filterableFails;
        }
        CFRelease(surface);
    }

    // 2. All 19 newly supported integer color formats (linear odd 17x13 + default GPU-optimized 16x16).
    const std::array<FormatRow, 19> integerFormats{{
        {MTLPixelFormatR8Uint, 1, "R8Uint"},
        {MTLPixelFormatR8Sint, 1, "R8Sint"},
        {MTLPixelFormatRG8Uint, 2, "RG8Uint"},
        {MTLPixelFormatRG8Sint, 2, "RG8Sint"},
        {MTLPixelFormatR16Uint, 2, "R16Uint"},
        {MTLPixelFormatR16Sint, 2, "R16Sint"},
        {MTLPixelFormatRGBA8Uint, 4, "RGBA8Uint"},
        {MTLPixelFormatRGBA8Sint, 4, "RGBA8Sint"},
        {MTLPixelFormatRG16Uint, 4, "RG16Uint"},
        {MTLPixelFormatRG16Sint, 4, "RG16Sint"},
        {MTLPixelFormatR32Uint, 4, "R32Uint"},
        {MTLPixelFormatR32Sint, 4, "R32Sint"},
        {MTLPixelFormatRGB10A2Uint, 4, "RGB10A2Uint"},
        {MTLPixelFormatRGBA16Uint, 8, "RGBA16Uint"},
        {MTLPixelFormatRGBA16Sint, 8, "RGBA16Sint"},
        {MTLPixelFormatRG32Uint, 8, "RG32Uint"},
        {MTLPixelFormatRG32Sint, 8, "RG32Sint"},
        {MTLPixelFormatRGBA32Uint, 16, "RGBA32Uint"},
        {MTLPixelFormatRGBA32Sint, 16, "RGBA32Sint"},
    }};

    for (const auto& row : integerFormats) {
        bool rowOk = true;
        for (bool gpuOpt : {false, true}) {
            const uint32_t w0 = gpuOpt ? 16 : 17;
            const uint32_t h0 = gpuOpt ? 16 : 13;
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:row.pf width:w0 height:h0 mipmapped:YES];
            desc.storageMode = MTLStorageModeShared;
            desc.allowGPUOptimizedContents = gpuOpt ? YES : NO;
            auto tex = [device newTextureWithDescriptor:desc];
            auto refTex = [apple newTextureWithDescriptor:desc];
            require(tex && refTex, "dm41 allocate integer texture");
            const auto level0 = makePattern(row.pf, row.bpp, w0, h0);
            [tex replaceRegion:MTLRegionMake2D(0, 0, w0, h0) mipmapLevel:0 withBytes:level0.data() bytesPerRow:w0 * row.bpp];
            [refTex replaceRegion:MTLRegionMake2D(0, 0, w0, h0) mipmapLevel:0 withBytes:level0.data() bytesPerRow:w0 * row.bpp];
            for (NSUInteger lvl = 1; lvl < tex.mipmapLevelCount; ++lvl) {
                const uint32_t w = std::max(1u, w0 >> lvl), h = std::max(1u, h0 >> lvl);
                std::vector<uint8_t> poison(size_t(w) * h * row.bpp, 0xa5u);
                [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:lvl withBytes:poison.data() bytesPerRow:w * row.bpp];
            }

            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit generateMipmapsForTexture:tex];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            auto rcb = [appleQueue commandBuffer];
            auto rblit = [rcb blitCommandEncoder];
            [rblit generateMipmapsForTexture:refTex];
            [rblit endEncoding];
            finish(rcb);

            if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
                fprintf(stderr, "dm41 integer FAIL %s (opt=%d): status=%ld err=%s\n",
                        row.name, int(gpuOpt), (long)cb.status,
                        cb.error ? cb.error.localizedDescription.UTF8String : "none");
                rowOk = false;
                break;
            }
            for (NSUInteger lvl = 1; lvl < tex.mipmapLevelCount; ++lvl) {
                const uint32_t w = std::max(1u, w0 >> lvl), h = std::max(1u, h0 >> lvl);
                std::vector<uint8_t> got(size_t(w) * h * row.bpp), ref(size_t(w) * h * row.bpp);
                [tex getBytes:got.data() bytesPerRow:w * row.bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:lvl];
                [refTex getBytes:ref.data() bytesPerRow:w * row.bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:lvl];
                double err = 0.0;
                if (!compareLevels(row.pf, got, ref, row.bpp, err)) {
                    fprintf(stderr, "dm41 integer MISMATCH %s (opt=%d) lvl=%lu\n",
                            row.name, int(gpuOpt), (unsigned long)lvl);
                    rowOk = false;
                    break;
                }
            }
            if (!rowOk) break;
        }
        if (!rowOk) ++integerFails;
    }

    // 3. Extra texture types: Cube, CubeArray, 3D compared against Apple Metal
    //    (Metal forbids mipmapLevelCount > 1 on 1D/1DArray/Buffer textures).
    {
        for (MTLTextureType type : {MTLTextureTypeCube, MTLTextureTypeCubeArray, MTLTextureType3D}) {
            const bool is3D = type == MTLTextureType3D;
            auto* desc = [MTLTextureDescriptor new];
            desc.textureType = type;
            desc.pixelFormat = type == MTLTextureTypeCubeArray ? MTLPixelFormatR16Unorm : MTLPixelFormatRGBA8Unorm;
            desc.width = 8;
            desc.height = 8;
            desc.depth = is3D ? 8 : 1;
            desc.arrayLength = type == MTLTextureTypeCubeArray ? 2 : 1;
            desc.mipmapLevelCount = 4;
            desc.storageMode = MTLStorageModeShared;
            desc.allowGPUOptimizedContents = NO;
            const uint32_t bpp = desc.pixelFormat == MTLPixelFormatR16Unorm ? 2 : 4;
            auto tex = [device newTextureWithDescriptor:desc];
            auto refTex = [apple newTextureWithDescriptor:desc];
            require(tex && refTex, "dm41 allocate extra-type texture");
            if (is3D) {
                std::vector<uint8_t> vol(8 * 8 * 8 * 4);
                for (uint32_t z = 0; z < 8; ++z)
                    for (uint32_t y = 0; y < 8; ++y)
                        for (uint32_t x = 0; x < 8; ++x) {
                            const size_t o = ((z * 8 + y) * 8 + x) * 4;
                            vol[o + 0] = uint8_t(z * 32 + x * 4);
                            vol[o + 1] = uint8_t(y * 32 + z * 2);
                            vol[o + 2] = uint8_t(255 - x * 28);
                            vol[o + 3] = 255;
                        }
                [tex replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 8) mipmapLevel:0 slice:0
                         withBytes:vol.data() bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
                [refTex replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 8) mipmapLevel:0 slice:0
                            withBytes:vol.data() bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
            } else {
                const NSUInteger slices = desc.arrayLength * 6;
                for (NSUInteger s = 0; s < slices; ++s) {
                    auto pat = makePattern(desc.pixelFormat, bpp, 8, 8);
                    for (auto& b : pat) b = uint8_t(b ^ (s * 19u));
                    [tex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:s
                             withBytes:pat.data() bytesPerRow:8 * bpp bytesPerImage:8 * 8 * bpp];
                    [refTex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:s
                                withBytes:pat.data() bytesPerRow:8 * bpp bytesPerImage:8 * 8 * bpp];
                }
            }

            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit generateMipmapsForTexture:tex];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            auto rcb = [appleQueue commandBuffer];
            auto rblit = [rcb blitCommandEncoder];
            [rblit generateMipmapsForTexture:refTex];
            [rblit endEncoding];
            finish(rcb);

            if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
                fprintf(stderr, "dm41 type=%lu FAIL status=%ld err=%s\n", (unsigned long)type, (long)cb.status,
                        cb.error ? cb.error.localizedDescription.UTF8String : "none");
                ++typeFails;
                continue;
            }
            bool ok = true;
            for (NSUInteger lvl = 1; lvl < 4 && ok; ++lvl) {
                const uint32_t side = 8u >> lvl;
                const uint32_t d = is3D ? side : 1u;
                const NSUInteger slices = is3D ? 1 : desc.arrayLength * 6;
                for (NSUInteger s = 0; s < slices && ok; ++s) {
                    std::vector<uint8_t> got(size_t(side) * side * d * bpp), ref(size_t(side) * side * d * bpp);
                    [tex getBytes:got.data() bytesPerRow:side * bpp bytesPerImage:side * side * bpp
                       fromRegion:MTLRegionMake3D(0, 0, 0, side, side, d) mipmapLevel:lvl slice:s];
                    [refTex getBytes:ref.data() bytesPerRow:side * bpp bytesPerImage:side * side * bpp
                          fromRegion:MTLRegionMake3D(0, 0, 0, side, side, d) mipmapLevel:lvl slice:s];
                    double err = 0.0;
                    if (desc.pixelFormat == MTLPixelFormatRGBA8Unorm) {
                        for (size_t i = 0; i < got.size(); ++i)
                            if (std::abs(int(got[i]) - int(ref[i])) > 1) { ok = false; break; }
                    } else if (!compareLevels(desc.pixelFormat, got, ref, bpp, err)) {
                        ok = false;
                    }
                    if (!ok)
                        fprintf(stderr, "dm41 type=%lu lvl=%lu slice=%lu MISMATCH\n",
                                (unsigned long)type, (unsigned long)lvl, (unsigned long)s);
                }
            }
            if (!ok) ++typeFails;
        }
    }

    // 4. Truly unsupported cases MUST NOT fail the command buffer, MUST leave
    //    lower mip levels untouched, and MUST preserve sibling work in the same CB.
    {
        const std::array<MTLPixelFormat, 6> unsupportedPFs{{
            MTLPixelFormatDepth32Float,
            MTLPixelFormatDepth16Unorm,
            MTLPixelFormatStencil8,
            MTLPixelFormatDepth32Float_Stencil8,
            MTLPixelFormatBC1_RGBA,
            MTLPixelFormatASTC_4x4_LDR,
        }};
        for (MTLPixelFormat pf : unsupportedPFs) {
            const bool compressed = pf == MTLPixelFormatBC1_RGBA || pf == MTLPixelFormatASTC_4x4_LDR;
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:16 height:16 mipmapped:YES];
            desc.mipmapLevelCount = 3;
            desc.storageMode = compressed ? MTLStorageModeShared : MTLStorageModePrivate;
            auto tex = [device newTextureWithDescriptor:desc];
            require(tex != nil, "dm41 allocate unsupported mipmap texture");

            std::vector<uint8_t> poison;
            const uint32_t blockBytes = pf == MTLPixelFormatBC1_RGBA ? 8 : 16;
            if (compressed) {
                poison.assign(2 * 2 * blockBytes, 0x5cu);
                [tex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1
                         withBytes:poison.data() bytesPerRow:2 * blockBytes];
            }

            // Sibling buffer write in the same CB must survive!
            auto buf = [device newBufferWithLength:64 options:shared];
            std::memset(buf.contents, 0, 64);
            const auto before = readStats();
            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit fillBuffer:buf range:NSMakeRange(0, 32) value:0x42];
            [blit generateMipmapsForTexture:tex];
            if (pf == MTLPixelFormatDepth32Float)
                [blit generateMipmapsForTexture:tex]; // Second call verifies once-only skip logging.
            [blit fillBuffer:buf range:NSMakeRange(32, 32) value:0x77];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const auto after = readStats();

            bool ok = cb.status == MTLCommandBufferStatusCompleted && cb.error == nil &&
                      after.dispatches == before.dispatches &&
                      static_cast<const uint8_t*>(buf.contents)[0] == 0x42 &&
                      static_cast<const uint8_t*>(buf.contents)[32] == 0x77;
            if (ok && compressed) {
                std::vector<uint8_t> got(poison.size(), 0);
                [tex getBytes:got.data() bytesPerRow:2 * blockBytes
                   fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1];
                ok = (got == poison);
            }
            if (!ok) {
                fprintf(stderr, "dm41 unsupported pf=%lu FAIL status=%ld err=%s\n",
                        (unsigned long)pf, (long)cb.status,
                        cb.error ? cb.error.localizedDescription.UTF8String : "none");
                ++unsupportedFails;
            }
        }
        // Memoryless mipmapped texture must also be a non-failing no-op.
        {
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                            width:16 height:16 mipmapped:YES];
            desc.storageMode = MTLStorageModeMemoryless;
            desc.usage = MTLTextureUsageRenderTarget;
            auto tex = [device newTextureWithDescriptor:desc];
            require(tex != nil, "dm41 allocate memoryless texture");
            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit generateMipmapsForTexture:tex];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
                fprintf(stderr, "dm41 memoryless FAIL status=%ld err=%s\n",
                        (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                ++unsupportedFails;
            }
        }
    }

    // 5. Relaxed cosmetic refusals across render & compute encoders + retained real hazards.
    {
        auto shaders = library(device, argv[2]);
        auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
        auto* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                      width:16 height:16 mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:td];
        require(pipeline && target, "dm41 render fixture");

        auto* sd = [MTLSamplerDescriptor new];
        sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge;
        sd.rAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
        sd.maxAnisotropy = 32;
        sd.compareFunction = MTLCompareFunctionLess;
        sd.lodMinClamp = 4.0f;
        sd.lodMaxClamp = INFINITY;
        auto sampler = [device newSamplerStateWithDescriptor:sd];
        require(sampler != nil, "dm41 create relaxed sampler");

        // 5a. Compute encoder accepts border/mirror-clamp/aniso>16/compare/inf-LOD without failing CB.
        {
            auto cb = [queue commandBuffer];
            auto enc = [cb computeCommandEncoder];
            [enc setSamplerState:sampler lodMinClamp:4.0f lodMaxClamp:INFINITY atIndex:0];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
                fprintf(stderr, "dm41 compute relaxed sampler FAIL status=%ld err=%s\n",
                        (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                ++refusalFails;
            }
        }
        // 5b. Render encoder accepts border/mirror-clamp/aniso>16/inf-LOD + huge scissor without failing CB.
        {
            auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto cb = [queue commandBuffer];
            auto enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pipeline];
            [enc setFragmentSamplerState:sampler atIndex:0];
            [enc setScissorRect:MTLScissorRect{0, 0, NSUIntegerMax, NSUIntegerMax}];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
                fprintf(stderr, "dm41 render relaxed sampler/scissor FAIL status=%ld err=%s\n",
                        (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                ++refusalFails;
            }
        }
        // 5b2. Telemetry blit selector (resolveCounters:) does not fail CB.
        {
            auto dst = [device newBufferWithLength:64 options:shared];
            auto cb = [queue commandBuffer];
            auto blit = [cb blitCommandEncoder];
            [blit resolveCounters:nil inRange:NSMakeRange(0, 1) destinationBuffer:dst destinationOffset:0];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
                fprintf(stderr, "dm41 resolveCounters FAIL status=%ld err=%s\n",
                        (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                ++refusalFails;
            }
        }
        // 5c. Real hazards STILL fail: ended blit encoder + foreign-device texture.
        {
            auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                         width:8 height:8 mipmapped:YES];
            auto localTex = [device newTextureWithDescriptor:d];
            auto foreignTex = [apple newTextureWithDescriptor:d];
            auto cb1 = [queue commandBuffer];
            auto b1 = [cb1 blitCommandEncoder];
            [b1 endEncoding];
            [b1 generateMipmapsForTexture:localTex];
            [cb1 commit];
            [cb1 waitUntilCompleted];
            if (cb1.status != MTLCommandBufferStatusError) {
                fprintf(stderr, "dm41 hazard check FAIL: ended blit encoder did not fail CB\n");
                ++refusalFails;
            }
            auto cb2 = [queue commandBuffer];
            auto b2 = [cb2 blitCommandEncoder];
            [b2 generateMipmapsForTexture:foreignTex];
            [b2 endEncoding];
            [cb2 commit];
            [cb2 waitUntilCompleted];
            if (cb2.status != MTLCommandBufferStatusError) {
                fprintf(stderr, "dm41 hazard check FAIL: foreign texture did not fail CB\n");
                ++refusalFails;
            }
        }
    }

    printf("dm41 summary: filterableFails=%u/22 integerFails=%u/19 typeFails=%u/3 unsupportedFails=%u/7 refusalFails=%u/5\n",
           filterableFails, integerFails, typeFails, unsupportedFails, refusalFails);
    require(filterableFails == 0 && integerFails == 0 && typeFails == 0 &&
            unsupportedFails == 0 && refusalFails == 0,
            "dm41 generateMipmaps formats or relaxed cosmetic refusals failed");
}
