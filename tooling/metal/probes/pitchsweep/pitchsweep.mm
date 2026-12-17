/* SPDX-License-Identifier: MIT */
// pitchsweep: standalone arm64 offscreen Metal row-pitch sweep tool.
// Sweeps texture creation/upload/view/mip/heap/render/resolve/blit/IOSurface/cross-process
// paths across 7 formats x widths (1..80, 600..760) x multiple heights, verifying via
// GPU sampling AND blit readback, reporting first wrong texel and measured shear in bytes/row.

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mach/mach_time.h>
#include <spawn.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

@interface NSObject (PitchSweepDevicePrivate)
- (NSUInteger)deviceLinearTextureAlignmentBytes;
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes;
- (NSUInteger)iosurfaceTextureAlignmentBytes;
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes;
- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor*)desc;
@end

namespace {

static double now_sec() {
    static mach_timebase_info_data_t tb{};
    if (!tb.denom) mach_timebase_info(&tb);
    return double(mach_absolute_time()) * double(tb.numer) / double(tb.denom) * 1e-9;
}

static inline uint32_t align_up(uint32_t v, uint32_t a) {
    return a ? ((v + a - 1u) / a) * a : v;
}

// Non-periodic hash of (x, y, salt) so every texel is distinct across widths up to 16K.
static inline uint32_t hash_xy(uint32_t x, uint32_t y, uint32_t salt = 0) {
    uint32_t h = (x + 1u) * 0x9E3779B1u ^ (y + 1u) * 0x85EBCA77u ^ (salt * 0xC2B2AE3Du);
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return h;
}

static inline uint16_t float_to_f16(float f) {
    __fp16 h = (__fp16)f;
    uint16_t u = 0;
    memcpy(&u, &h, 2);
    return u;
}

static inline float f16_to_float(uint16_t u) {
    __fp16 h = 0;
    memcpy(&h, &u, 2);
    return (float)h;
}

enum FmtId : uint32_t {
    FMT_A8 = 0,
    FMT_R8,
    FMT_RG8,
    FMT_BGRA8,
    FMT_RGBA8,
    FMT_RG16F,
    FMT_RGBA16F,
    FMT_COUNT
};

struct FmtSpec {
    FmtId id;
    const char* name;
    MTLPixelFormat mtl;
    uint32_t bpp;
    bool isFloat;
    uint32_t channels;
};

static const FmtSpec kFormats[FMT_COUNT] = {
    {FMT_A8,      "A8",      MTLPixelFormatA8Unorm,      1, false, 1},
    {FMT_R8,      "R8",      MTLPixelFormatR8Unorm,      1, false, 1},
    {FMT_RG8,     "RG8",     MTLPixelFormatRG8Unorm,     2, false, 2},
    {FMT_BGRA8,   "BGRA8",   MTLPixelFormatBGRA8Unorm,   4, false, 4},
    {FMT_RGBA8,   "RGBA8",   MTLPixelFormatRGBA8Unorm,   4, false, 4},
    {FMT_RG16F,   "RG16F",   MTLPixelFormatRG16Float,    4, true,  2},
    {FMT_RGBA16F, "RGBA16F", MTLPixelFormatRGBA16Float,  8, true,  4},
};

// 3 compact MRT groups for fast batched GPU rendering across all 7 formats at identical (W, H):
// Group 0: {A8, R8, RG8} (4 B/px), Group 1: {BGRA8, RGBA8} (8 B/px), Group 2: {RG16F, RGBA16F} (12 B/px).
struct MrtGroup {
    uint32_t count;
    FmtId fmts[3];
};
static const MrtGroup kMrtGroups[3] = {
    {3, {FMT_A8, FMT_R8, FMT_RG8}},
    {2, {FMT_BGRA8, FMT_RGBA8, FMT_A8}},
    {2, {FMT_RG16F, FMT_RGBA16F, FMT_A8}},
};

struct Pixel4 {
    float c[4];
};

static inline Pixel4 expected_pixel(FmtId fid, uint32_t x, uint32_t y, uint32_t salt = 0) {
    const uint32_t h = hash_xy(x, y, salt);
    auto b8 = [](uint32_t v) -> float { return float(1u + (v % 254u)); };
    switch (fid) {
    case FMT_A8:      return {{0.0f, 0.0f, 0.0f, b8(h)}};
    case FMT_R8:      return {{b8(h), 0.0f, 0.0f, 255.0f}};
    case FMT_RG8:     return {{b8(h), b8(h >> 8), 0.0f, 255.0f}};
    case FMT_BGRA8:   return {{b8(h), b8(h >> 8), b8(h >> 16), b8(h >> 24)}};
    case FMT_RGBA8:   return {{b8(h), b8(h >> 8), b8(h >> 16), b8(h >> 24)}};
    case FMT_RG16F:   return {{float(1u + (x & 1023u)), float(1u + ((y * 17u + (h & 31u)) & 1023u)), 0.0f, 1.0f}};
    case FMT_RGBA16F: return {{float(1u + (x & 1023u)), float(1u + (y & 1023u)),
                               float(1u + ((x ^ y) & 1023u)), float(1u + (h & 1023u))}};
    default:          return {{0, 0, 0, 0}};
    }
}

static inline void write_texel_bytes(FmtId fid, uint8_t* dst, uint32_t x, uint32_t y, uint32_t salt = 0) {
    Pixel4 p = expected_pixel(fid, x, y, salt);
    switch (fid) {
    case FMT_A8:
        dst[0] = uint8_t(p.c[3]);
        break;
    case FMT_R8:
        dst[0] = uint8_t(p.c[0]);
        break;
    case FMT_RG8:
        dst[0] = uint8_t(p.c[0]);
        dst[1] = uint8_t(p.c[1]);
        break;
    case FMT_BGRA8:
        dst[0] = uint8_t(p.c[2]);
        dst[1] = uint8_t(p.c[1]);
        dst[2] = uint8_t(p.c[0]);
        dst[3] = uint8_t(p.c[3]);
        break;
    case FMT_RGBA8:
        dst[0] = uint8_t(p.c[0]);
        dst[1] = uint8_t(p.c[1]);
        dst[2] = uint8_t(p.c[2]);
        dst[3] = uint8_t(p.c[3]);
        break;
    case FMT_RG16F: {
        uint16_t h[2] = {float_to_f16(p.c[0]), float_to_f16(p.c[1])};
        memcpy(dst, h, 4);
        break;
    }
    case FMT_RGBA16F: {
        uint16_t h[4] = {float_to_f16(p.c[0]), float_to_f16(p.c[1]),
                         float_to_f16(p.c[2]), float_to_f16(p.c[3])};
        memcpy(dst, h, 8);
        break;
    }
    default: break;
    }
}

static inline Pixel4 decode_texel_bytes(FmtId fid, const uint8_t* src) {
    switch (fid) {
    case FMT_A8:      return {{0.0f, 0.0f, 0.0f, float(src[0])}};
    case FMT_R8:      return {{float(src[0]), 0.0f, 0.0f, 255.0f}};
    case FMT_RG8:     return {{float(src[0]), float(src[1]), 0.0f, 255.0f}};
    case FMT_BGRA8:   return {{float(src[2]), float(src[1]), float(src[0]), float(src[3])}};
    case FMT_RGBA8:   return {{float(src[0]), float(src[1]), float(src[2]), float(src[3])}};
    case FMT_RG16F: {
        uint16_t h[2]; memcpy(h, src, 4);
        return {{f16_to_float(h[0]), f16_to_float(h[1]), 0.0f, 1.0f}};
    }
    case FMT_RGBA16F: {
        uint16_t h[4]; memcpy(h, src, 8);
        return {{f16_to_float(h[0]), f16_to_float(h[1]), f16_to_float(h[2]), f16_to_float(h[3])}};
    }
    default: return {{0, 0, 0, 0}};
    }
}

static inline bool active_channel(FmtId fid, int ch) {
    switch (fid) {
    case FMT_A8:      return ch == 3;
    case FMT_R8:      return ch == 0;
    case FMT_RG8:     return ch == 0 || ch == 1;
    case FMT_BGRA8:   return true;
    case FMT_RGBA8:   return true;
    case FMT_RG16F:   return ch == 0 || ch == 1;
    case FMT_RGBA16F: return true;
    default: return false;
    }
}

static inline bool pixel_equal(FmtId fid, const Pixel4& a, const Pixel4& b) {
    for (int c = 0; c < 4; ++c) {
        if (!active_channel(fid, c)) continue;
        if (std::isnan(a.c[c]) || std::isnan(b.c[c])) return false;
        if (std::fabs(a.c[c] - b.c[c]) > 0.5f) return false;
    }
    return true;
}

static void fill_pattern(FmtId fid, uint8_t* base, uint32_t w, uint32_t h, uint32_t bpr, uint32_t salt = 0) {
    const uint32_t bpp = kFormats[fid].bpp;
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = base + size_t(y) * bpr;
        for (uint32_t x = 0; x < w; ++x)
            write_texel_bytes(fid, row + size_t(x) * bpp, x, y, salt);
    }
}

struct FailureRec {
    std::string path;
    std::string fmt;
    uint32_t w = 0, h = 0, bpr = 0;
    std::string readMode;
    uint32_t badX = 0, badY = 0;
    Pixel4 expected{}, actual{};
    int srcX = -1, srcY = -1;
    int shearBpr = 0;
    bool shearFound = false;
    float shearMatchPct = 0.0f;
    std::string note;
};

struct PathStats {
    std::string name;
    uint64_t pass = 0, fail = 0, skip = 0;
    double sec = 0.0;
    std::vector<FailureRec> firstPerFmt;
};

static void diagnose_mismatch(FmtId fid, uint32_t w, uint32_t h, uint32_t knownWriteBpr, uint32_t salt,
                              const std::vector<Pixel4>& got, FailureRec& rec) {
    const uint32_t bpp = kFormats[fid].bpp;
    int matches = 0, msx = -1, msy = -1;
    for (uint32_t sy = 0; sy < h && matches < 2; ++sy) {
        for (uint32_t sx = 0; sx < w && matches < 2; ++sx) {
            if (pixel_equal(fid, expected_pixel(fid, sx, sy, salt), rec.actual)) {
                msx = int(sx); msy = int(sy);
                ++matches;
            }
        }
    }
    if (matches == 1) { rec.srcX = msx; rec.srcY = msy; }

    bool allZero = true;
    for (uint32_t i = 0; i < w * h && allZero; ++i)
        for (int c = 0; c < 4; ++c)
            if (active_channel(fid, c) && got[i].c[c] != 0.0f) { allZero = false; break; }
    if (allZero) { rec.note = "all-zero"; return; }

    std::vector<uint32_t> writePitches;
    if (knownWriteBpr >= w * bpp) writePitches.push_back(knownWriteBpr);
    for (uint32_t al : {1u, 4u, 16u, 64u, 128u, 256u, 512u}) {
        uint32_t p = align_up(w * bpp, al);
        if (std::find(writePitches.begin(), writePitches.end(), p) == writePitches.end())
            writePitches.push_back(p);
    }

    std::vector<std::pair<uint32_t, uint32_t>> probes;
    for (uint32_t y = 1; y < h; ++y) {
        uint32_t step = std::max(1u, w / 16u);
        for (uint32_t x = 0; x < w; x += step) probes.push_back({x, y});
    }
    if (probes.empty()) return;

    float bestPct = 0.0f;
    int bestDelta = 0;
    uint32_t bestWp = 0;
    for (uint32_t wp : writePitches) {
        std::vector<uint8_t> raw(size_t(wp) * h, 0);
        fill_pattern(fid, raw.data(), w, h, wp, salt);
        const size_t totalBytes = raw.size();
        for (int dp = -512; dp <= 512; ++dp) {
            if (dp == 0) continue;
            int64_t rp = int64_t(wp) + dp;
            if (rp <= 0) continue;
            uint32_t ok = 0, tested = 0;
            for (auto [x, y] : probes) {
                int64_t off = int64_t(y) * rp + int64_t(x) * bpp;
                if (off < 0 || size_t(off) + bpp > totalBytes) continue;
                ++tested;
                if (pixel_equal(fid, decode_texel_bytes(fid, raw.data() + off), got[size_t(y) * w + x]))
                    ++ok;
            }
            if (tested >= 4) {
                float pct = 100.0f * float(ok) / float(tested);
                if (pct > bestPct) { bestPct = pct; bestDelta = dp; bestWp = wp; }
            }
        }
        if (bestPct >= 99.0f) break;
    }

    if (bestPct >= 75.0f) {
        rec.shearFound = true;
        rec.shearBpr = bestDelta;
        rec.shearMatchPct = bestPct;
        char buf[96];
        snprintf(buf, sizeof(buf), "wp=%u rp=%d", bestWp, int(bestWp) + bestDelta);
        rec.note = buf;
    } else if (rec.srcX >= 0 && rec.badY > 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "no-linear-fit dx=%lld dy=%lld",
                 (long long)(int64_t(rec.srcX) - int64_t(rec.badX)),
                 (long long)(int64_t(rec.srcY) - int64_t(rec.badY)));
        rec.note = buf;
    } else {
        rec.note = "unmatched";
    }
}

static bool verify_pixels(FmtId fid, uint32_t w, uint32_t h, uint32_t knownWriteBpr, uint32_t salt,
                          const std::vector<Pixel4>& got, const std::string& path,
                          const std::string& readMode, FailureRec& outFail, bool deepDiag = true) {
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const Pixel4 exp = expected_pixel(fid, x, y, salt);
            const Pixel4 act = got[size_t(y) * w + x];
            if (!pixel_equal(fid, exp, act)) {
                outFail = FailureRec{};
                outFail.path = path;
                outFail.fmt = kFormats[fid].name;
                outFail.w = w;
                outFail.h = h;
                outFail.bpr = knownWriteBpr;
                outFail.readMode = readMode;
                outFail.badX = x;
                outFail.badY = y;
                outFail.expected = exp;
                outFail.actual = act;
                if (deepDiag) diagnose_mismatch(fid, w, h, knownWriteBpr, salt, got, outFail);
                return false;
            }
        }
    }
    return true;
}

static NSString* const kMetalSource = @R"(
#include <metal_stdlib>
using namespace metal;

struct QuadUniforms {
    uint width;
    uint height;
    uint xOffset;
    uint yOffset;
    uint rtWidth;
    uint rtHeight;
    uint isFloat;
    uint normalized;
    uint mipLevel;
    uint pad0;
};

struct VSOut {
    float4 pos [[position]];
    float2 px;
};

vertex VSOut vs_quad(uint vid [[vertex_id]], constant QuadUniforms& u [[buffer(0)]]) {
    const float2 corners[6] = {
        float2(0, 0), float2(1, 0), float2(0, 1),
        float2(1, 0), float2(1, 1), float2(0, 1)
    };
    float2 c = corners[vid];
    float x = float(u.xOffset) + c.x * float(u.width);
    float y = float(u.yOffset) + c.y * float(u.height);
    float ndcX = (x / float(u.rtWidth)) * 2.0 - 1.0;
    float ndcY = 1.0 - (y / float(u.rtHeight)) * 2.0;
    VSOut o;
    o.pos = float4(ndcX, ndcY, 0.0, 1.0);
    o.px = float2(c.x * float(u.width), c.y * float(u.height));
    return o;
}

fragment float4 fs_sample_2d(VSOut in [[stage_in]],
                             texture2d<float> tex [[texture(0)]],
                             sampler samp [[sampler(0)]],
                             constant QuadUniforms& u [[buffer(0)]]) {
    float2 coord = u.normalized ? (in.px / float2(float(u.width), float(u.height))) : in.px;
    float4 v = tex.sample(samp, coord, level(float(u.mipLevel)));
    return u.isFloat ? v : rint(v * 255.0);
}

struct TexArgBuf {
    texture2d<float> tex [[id(0)]];
    sampler samp [[id(1)]];
};

fragment float4 fs_sample_argbuf(VSOut in [[stage_in]],
                                 constant TexArgBuf& ab [[buffer(1)]],
                                 constant QuadUniforms& u [[buffer(0)]]) {
    float2 coord = in.px / float2(float(u.width), float(u.height));
    float4 v = ab.tex.sample(ab.samp, coord, level(0.0));
    return u.isFloat ? v : rint(v * 255.0);
}

static inline uint gpu_hash(uint x, uint y, uint salt) {
    uint h = (x + 1u) * 0x9E3779B1u ^ (y + 1u) * 0x85EBCA77u ^ (salt * 0xC2B2AE3Du);
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return h;
}

static inline float gpu_b8(uint v) { return float(1u + (v % 254u)) / 255.0; }

static inline float4 eval_fmt(uint fmtId, uint x, uint y, uint salt) {
    uint h = gpu_hash(x, y, salt);
    if (fmtId == 0u) return float4(0, 0, 0, gpu_b8(h));
    if (fmtId == 1u) return float4(gpu_b8(h), 0, 0, 1);
    if (fmtId == 2u) return float4(gpu_b8(h), gpu_b8(h >> 8), 0, 1);
    if (fmtId == 3u || fmtId == 4u)
        return float4(gpu_b8(h), gpu_b8(h >> 8), gpu_b8(h >> 16), gpu_b8(h >> 24));
    if (fmtId == 5u)
        return float4(float(1u + (x & 1023u)), float(1u + ((y * 17u + (h & 31u)) & 1023u)), 0, 1);
    return float4(float(1u + (x & 1023u)), float(1u + (y & 1023u)),
                  float(1u + ((x ^ y) & 1023u)), float(1u + (h & 1023u)));
}

vertex float4 vs_full(uint vid [[vertex_id]]) {
    const float2 pos[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };
    return float4(pos[vid], 0.0, 1.0);
}

struct MrtGenUniforms {
    uint fmt0, fmt1, fmt2, pad;
    uint salt0, salt1, salt2, pad2;
};

struct Out3 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; };
struct Out2 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };

fragment Out3 fs_gen_mrt3(float4 pos [[position]], constant MrtGenUniforms& u [[buffer(0)]]) {
    uint x = uint(pos.x), y = uint(pos.y);
    return { eval_fmt(u.fmt0, x, y, u.salt0), eval_fmt(u.fmt1, x, y, u.salt1), eval_fmt(u.fmt2, x, y, u.salt2) };
}

fragment Out2 fs_gen_mrt2(float4 pos [[position]], constant MrtGenUniforms& u [[buffer(0)]]) {
    uint x = uint(pos.x), y = uint(pos.y);
    return { eval_fmt(u.fmt0, x, y, u.salt0), eval_fmt(u.fmt1, x, y, u.salt1) };
}

struct FbfOut6 {
    float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]];
    float4 c3 [[color(3)]]; float4 c4 [[color(4)]]; float4 c5 [[color(5)]];
};
struct FbfOut4 {
    float4 c0 [[color(0)]]; float4 c1 [[color(1)]];
    float4 c2 [[color(2)]]; float4 c3 [[color(3)]];
};

fragment FbfOut6 fs_fbf_copy3(float4 p0 [[color(0)]], float4 p1 [[color(1)]], float4 p2 [[color(2)]]) {
    return { p0, p1, p2, p0, p1, p2 };
}
fragment FbfOut4 fs_fbf_copy2(float4 p0 [[color(0)]], float4 p1 [[color(1)]]) {
    return { p0, p1, p0, p1 };
}

struct CompUniforms { uint width, height, outBase, isFloat, useRead, pad0; };
struct GenUniforms { uint fmtId, salt; };

kernel void cs_sample_2d(texture2d<float, access::sample> tex [[texture(0)]],
                         sampler samp [[sampler(0)]],
                         device half4* outBuf [[buffer(0)]],
                         constant CompUniforms& u [[buffer(1)]],
                         uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= u.width || gid.y >= u.height) return;
    float4 v = u.useRead ? tex.read(gid)
                         : tex.sample(samp, (float2(gid) + 0.5) / float2(float(u.width), float(u.height)));
    float4 res = u.isFloat ? v : rint(v * 255.0);
    outBuf[u.outBase + gid.y * u.width + gid.x] = half4(res);
}

kernel void cs_write_pattern(texture2d<float, access::write> dst [[texture(0)]],
                             constant GenUniforms& g [[buffer(0)]],
                             uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;
    dst.write(eval_fmt(g.fmtId, gid.x, gid.y, g.salt), gid);
}
)";

struct QuadUniforms { uint32_t width, height, xOffset, yOffset, rtWidth, rtHeight, isFloat, normalized, mipLevel, pad0; };
struct MrtGenUniforms { uint32_t fmt0, fmt1, fmt2, pad, salt0, salt1, salt2, pad2; };
struct CompUniforms { uint32_t width, height, outBase, isFloat, useRead, pad0; };
struct GenUniforms { uint32_t fmtId, salt; };

struct GpuCtx {
    id<MTLDevice> dev = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLLibrary> lib = nil;
    id<MTLRenderPipelineState> samplePipe = nil;
    id<MTLRenderPipelineState> argSamplePipe = nil;
    id<MTLArgumentEncoder> argEncoder = nil;
    // Per MRT group (0..2): sysmem, gmem(depth), msaa, fbfGen(sys/gmem), fbfCopy(sys/gmem)
    id<MTLRenderPipelineState> mrtGen[3]{};
    id<MTLRenderPipelineState> mrtGenDepth[3]{};
    id<MTLRenderPipelineState> mrtGenMsaa[3]{};
    id<MTLRenderPipelineState> fbfGen[3]{};
    id<MTLRenderPipelineState> fbfGenDepth[3]{};
    id<MTLRenderPipelineState> fbfCopy[3]{};
    id<MTLRenderPipelineState> fbfCopyDepth[3]{};
    id<MTLComputePipelineState> compSamplePipe = nil;
    id<MTLComputePipelineState> compWritePipe = nil;
    id<MTLSamplerState> sampNearestNorm = nil;
    id<MTLSamplerState> sampNearestUnnorm = nil;
    id<MTLSamplerState> sampLinearNorm = nil;
    id<MTLSamplerState> sampRepeatNorm = nil;
    id<MTLSamplerState> sampClampZeroNorm = nil;
    id<MTLSamplerState> sampMipNearest = nil;
    id<MTLDepthStencilState> depthAlways = nil;
    NSUInteger minLinAlign[FMT_COUNT]{};
    uint32_t msaaCount = 4;

    bool init() {
        dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "No Metal device\n"); return false; }
        queue = [dev newCommandQueue];
        if (!queue) { fprintf(stderr, "No command queue\n"); return false; }
        NSError* err = nil;
        lib = [dev newLibraryWithSource:kMetalSource options:nil error:&err];
        if (!lib) { fprintf(stderr, "Shader compile failed: %s\n", err.localizedDescription.UTF8String); return false; }

        id<MTLFunction> vsQ = [lib newFunctionWithName:@"vs_quad"];
        id<MTLFunction> fsS = [lib newFunctionWithName:@"fs_sample_2d"];
        id<MTLFunction> fsAB = [lib newFunctionWithName:@"fs_sample_argbuf"];
        id<MTLFunction> vsF = [lib newFunctionWithName:@"vs_full"];
        id<MTLFunction> fsM3 = [lib newFunctionWithName:@"fs_gen_mrt3"];
        id<MTLFunction> fsM2 = [lib newFunctionWithName:@"fs_gen_mrt2"];
        id<MTLFunction> fsF3 = [lib newFunctionWithName:@"fs_fbf_copy3"];
        id<MTLFunction> fsF2 = [lib newFunctionWithName:@"fs_fbf_copy2"];
        id<MTLFunction> csS = [lib newFunctionWithName:@"cs_sample_2d"];
        id<MTLFunction> csW = [lib newFunctionWithName:@"cs_write_pattern"];

        MTLRenderPipelineDescriptor* rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vsQ;
        rpd.fragmentFunction = fsS;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        samplePipe = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!samplePipe) { fprintf(stderr, "samplePipe failed: %s\n", err.localizedDescription.UTF8String); return false; }

        if (fsAB) {
            rpd.fragmentFunction = fsAB;
            argSamplePipe = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            argEncoder = [fsAB newArgumentEncoderWithBufferIndex:1];
        }

        msaaCount = [dev supportsTextureSampleCount:4] ? 4 : ([dev supportsTextureSampleCount:2] ? 2 : 1);
        for (uint32_t i = 0; i < FMT_COUNT; ++i)
            minLinAlign[i] = [dev minimumLinearTextureAlignmentForPixelFormat:kFormats[i].mtl];

        for (uint32_t g = 0; g < 3; ++g) {
            const auto& grp = kMrtGroups[g];
            id<MTLFunction> genFn = (grp.count == 3) ? fsM3 : fsM2;
            id<MTLFunction> fbfFn = (grp.count == 3) ? fsF3 : fsF2;

            MTLRenderPipelineDescriptor* gd = [MTLRenderPipelineDescriptor new];
            gd.vertexFunction = vsF;
            gd.fragmentFunction = genFn;
            for (uint32_t c = 0; c < grp.count; ++c)
                gd.colorAttachments[c].pixelFormat = kFormats[grp.fmts[c]].mtl;
            mrtGen[g] = [dev newRenderPipelineStateWithDescriptor:gd error:&err];
            if (!mrtGen[g]) { fprintf(stderr, "mrtGen[%u] failed: %s\n", g, err.localizedDescription.UTF8String); return false; }

            gd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            mrtGenDepth[g] = [dev newRenderPipelineStateWithDescriptor:gd error:&err];
            if (!mrtGenDepth[g]) { fprintf(stderr, "mrtGenDepth[%u] failed: %s\n", g, err.localizedDescription.UTF8String); return false; }

            if (msaaCount > 1) {
                gd.depthAttachmentPixelFormat = MTLPixelFormatInvalid;
                gd.rasterSampleCount = msaaCount;
                mrtGenMsaa[g] = [dev newRenderPipelineStateWithDescriptor:gd error:&err];
                if (!mrtGenMsaa[g]) { fprintf(stderr, "mrtGenMsaa[%u] failed: %s\n", g, err.localizedDescription.UTF8String); return false; }
            }

            // FBF pipelines: c[0..count-1] = source, c[count..2*count-1] = dest
            MTLRenderPipelineDescriptor* fg = [MTLRenderPipelineDescriptor new];
            fg.vertexFunction = vsF;
            fg.fragmentFunction = genFn;
            for (uint32_t c = 0; c < grp.count; ++c) {
                fg.colorAttachments[c].pixelFormat = kFormats[grp.fmts[c]].mtl;
                fg.colorAttachments[grp.count + c].pixelFormat = kFormats[grp.fmts[c]].mtl;
                fg.colorAttachments[grp.count + c].writeMask = MTLColorWriteMaskNone;
            }
            fbfGen[g] = [dev newRenderPipelineStateWithDescriptor:fg error:&err];
            fg.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            fbfGenDepth[g] = [dev newRenderPipelineStateWithDescriptor:fg error:&err];

            MTLRenderPipelineDescriptor* fc = [MTLRenderPipelineDescriptor new];
            fc.vertexFunction = vsF;
            fc.fragmentFunction = fbfFn;
            for (uint32_t c = 0; c < grp.count; ++c) {
                fc.colorAttachments[c].pixelFormat = kFormats[grp.fmts[c]].mtl;
                fc.colorAttachments[c].writeMask = MTLColorWriteMaskNone;
                fc.colorAttachments[grp.count + c].pixelFormat = kFormats[grp.fmts[c]].mtl;
            }
            fbfCopy[g] = [dev newRenderPipelineStateWithDescriptor:fc error:&err];
            fc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            fbfCopyDepth[g] = [dev newRenderPipelineStateWithDescriptor:fc error:&err];
        }

        compSamplePipe = [dev newComputePipelineStateWithFunction:csS error:&err];
        compWritePipe = [dev newComputePipelineStateWithFunction:csW error:&err];
        if (!compSamplePipe || !compWritePipe) return false;

        auto mkSamp = [&](MTLSamplerMinMagFilter f, MTLSamplerMipFilter mf, MTLSamplerAddressMode a, BOOL norm) {
            MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
            sd.minFilter = f; sd.magFilter = f; sd.mipFilter = mf;
            sd.sAddressMode = a; sd.tAddressMode = a; sd.rAddressMode = a;
            sd.normalizedCoordinates = norm;
            return [dev newSamplerStateWithDescriptor:sd];
        };
        sampNearestNorm   = mkSamp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge, YES);
        sampNearestUnnorm = mkSamp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge, NO);
        sampLinearNorm    = mkSamp(MTLSamplerMinMagFilterLinear,  MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge, YES);
        sampRepeatNorm    = mkSamp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat, YES);
        sampClampZeroNorm = mkSamp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToZero, YES);
        sampMipNearest    = mkSamp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest,      MTLSamplerAddressModeClampToEdge, YES);

        MTLDepthStencilDescriptor* dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways;
        dsd.depthWriteEnabled = YES;
        depthAlways = [dev newDepthStencilStateWithDescriptor:dsd];
        return true;
    }
};

// Child process mode for cross-process IOSurface writes (CPU and batched MRT GPU).
static int run_child_worker() {
    GpuCtx gpu;
    if (!gpu.init()) return 2;

    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        if (strncmp(line, "QUIT", 4) == 0) break;
        char mode[16] = {};
        uint32_t count = 0;
        if (sscanf(line, "WRITE %15s %u", mode, &count) != 2) {
            printf("ERR bad_cmd\n");
            fflush(stdout);
            continue;
        }
        bool ok = true;
        @autoreleasepool {
            if (strcmp(mode, "CPU") == 0) {
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t sid = 0, fid = 0, w = 0, h = 0, salt = 0;
                    if (!fgets(line, sizeof(line), stdin) ||
                        sscanf(line, "%u %u %u %u %u", &sid, &fid, &w, &h, &salt) != 5 || fid >= FMT_COUNT) {
                        ok = false; continue;
                    }
                    IOSurfaceRef surf = IOSurfaceLookup(sid);
                    if (!surf) { ok = false; continue; }
                    IOSurfaceLock(surf, 0, nullptr);
                    fill_pattern(FmtId(fid), (uint8_t*)IOSurfaceGetBaseAddress(surf), w, h,
                                 uint32_t(IOSurfaceGetBytesPerRow(surf)), salt);
                    IOSurfaceUnlock(surf, 0, nullptr);
                    CFRelease(surf);
                }
            } else {
                // GPU MRT mode: each line is: <grp> <w> <h> <sid0> <salt0> <sid1> <salt1> [<sid2> <salt2>]
                id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                for (uint32_t i = 0; i < count; ++i) {
                    uint32_t g = 0, w = 0, h = 0;
                    uint32_t sids[3]{}, salts[3]{};
                    if (!fgets(line, sizeof(line), stdin)) { ok = false; continue; }
                    int n = sscanf(line, "%u %u %u %u %u %u %u %u %u",
                                   &g, &w, &h, &sids[0], &salts[0], &sids[1], &salts[1], &sids[2], &salts[2]);
                    if (g >= 3 || n < int(3 + 2 * kMrtGroups[g].count)) { ok = false; continue; }
                    const auto& grp = kMrtGroups[g];
                    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    bool allTex = true;
                    std::vector<IOSurfaceRef> held;
                    for (uint32_t c = 0; c < grp.count; ++c) {
                        IOSurfaceRef s = IOSurfaceLookup(sids[c]);
                        if (!s) { allTex = false; break; }
                        held.push_back(s);
                        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[grp.fmts[c]].mtl
                                                                                                      width:w height:h mipmapped:NO];
                        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                        id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td iosurface:s plane:0];
                        if (!tex) { allTex = false; break; }
                        rpd.colorAttachments[c].texture = tex;
                        rpd.colorAttachments[c].loadAction = MTLLoadActionClear;
                        rpd.colorAttachments[c].storeAction = MTLStoreActionStore;
                    }
                    if (allTex) {
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                        [enc setRenderPipelineState:gpu.mrtGen[g]];
                        MrtGenUniforms u{uint32_t(grp.fmts[0]), uint32_t(grp.fmts[1]), uint32_t(grp.fmts[2]), 0,
                                         salts[0], salts[1], salts[2], 0};
                        [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [enc endEncoding];
                    } else {
                        ok = false;
                    }
                    for (IOSurfaceRef s : held) CFRelease(s);
                }
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) ok = false;
            }
        }
        printf("%s\n", ok ? "OK" : "ERR");
        fflush(stdout);
    }
    return 0;
}

struct ChildPipe {
    pid_t pid = -1;
    FILE* toChild = nullptr;
    FILE* fromChild = nullptr;

    bool start(const char* selfPath) {
        int pIn[2], pOut[2];
        if (pipe(pIn) != 0 || pipe(pOut) != 0) return false;
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, pIn[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&fa, pOut[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&fa, pIn[0]);
        posix_spawn_file_actions_addclose(&fa, pIn[1]);
        posix_spawn_file_actions_addclose(&fa, pOut[0]);
        posix_spawn_file_actions_addclose(&fa, pOut[1]);
        char* args[] = {const_cast<char*>(selfPath), const_cast<char*>("--child"), nullptr};
        int rc = posix_spawn(&pid, selfPath, &fa, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&fa);
        close(pIn[0]); close(pOut[1]);
        if (rc != 0) { close(pIn[1]); close(pOut[0]); pid = -1; return false; }
        toChild = fdopen(pIn[1], "w");
        fromChild = fdopen(pOut[0], "r");
        return toChild && fromChild;
    }

    void stop() {
        if (toChild) { fprintf(toChild, "QUIT\n"); fflush(toChild); fclose(toChild); toChild = nullptr; }
        if (fromChild) { fclose(fromChild); fromChild = nullptr; }
        if (pid > 0) { int st = 0; waitpid(pid, &st, 0); pid = -1; }
    }
};

struct SweepItem {
    id<MTLTexture> tex = nil;
    FmtId fid = FMT_A8;
    uint32_t w = 0, h = 0, mip = 0, salt = 0;
    uint32_t writeBpr = 0;
    uint32_t blitBpr = 0;
    bool testSample = true;
    bool testBlit = true;
    bool testGetBytes = false;
    bool blitBprZero = false;
    bool unnormSampler = false;
    id<MTLSamplerState> customSampler = nil;
    std::string note;
};

struct Runner {
    GpuCtx& gpu;
    std::vector<PathStats> stats;
    std::vector<FailureRec> allFailures;
    uint64_t totalPass = 0, totalFail = 0, totalSkip = 0;

    id<MTLTexture> sampleRT = nil;
    id<MTLBuffer> sampleRTBuf = nil;
    id<MTLBuffer> blitReadBuf = nil;
    uint32_t rtW = 2048;
    uint32_t rtH = 2048;

    Runner(GpuCtx& g) : gpu(g) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                     width:rtW height:rtH mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        d.allowGPUOptimizedContents = NO;
        sampleRT = [gpu.dev newTextureWithDescriptor:d];
        sampleRTBuf = [gpu.dev newBufferWithLength:size_t(rtW) * rtH * 8 options:MTLResourceStorageModeShared];
        blitReadBuf = [gpu.dev newBufferWithLength:32u * 1024u * 1024u options:MTLResourceStorageModeShared];
    }

    void recordPass(PathStats& ps) { ++ps.pass; ++totalPass; }
    void recordSkip(PathStats& ps) { ++ps.skip; ++totalSkip; }
    void recordFail(PathStats& ps, const FailureRec& f) {
        ++ps.fail; ++totalFail;
        bool hasFmt = false;
        for (const auto& ex : ps.firstPerFmt)
            if (ex.fmt == f.fmt && ex.readMode == f.readMode) { hasFmt = true; break; }
        if (!hasFmt) ps.firstPerFmt.push_back(f);
        if (allFailures.size() < 5000) allFailures.push_back(f);
    }

    void verifyBatch(PathStats& ps, const std::vector<SweepItem>& items) {
        if (items.empty()) return;
        size_t idx = 0;
        while (idx < items.size()) {
            uint32_t curX = 0, curY = 0, shelfH = 0, usedY = 0;
            size_t end = idx;
            size_t blitOffset = 0;
            std::vector<uint32_t> xOffs, yOffs;
            std::vector<size_t> bOffs;
            std::vector<uint32_t> bPitches;

            while (end < items.size() && (end - idx) < 60) {
                const auto& it = items[end];
                uint32_t ix = 0, iy = 0, nextX = curX, nextY = curY, nextShelf = shelfH, nextUsedY = usedY;
                if (it.testSample) {
                    if (curX + it.w > rtW) {
                        nextX = 0;
                        nextY = curY + shelfH;
                        nextShelf = 0;
                    }
                    ix = nextX;
                    iy = nextY;
                    nextX += it.w;
                    nextShelf = std::max(nextShelf, it.h);
                    nextUsedY = std::max(nextUsedY, iy + it.h);
                }
                uint32_t bpp = kFormats[it.fid].bpp;
                uint32_t bp = it.blitBprZero ? 0u : (it.blitBpr ? it.blitBpr : (it.w * bpp));
                uint32_t stride = bp ? bp : (it.w * bpp);
                size_t alignOff = it.blitBprZero ? 256u : 16u;
                size_t alignedOff = (blitOffset + alignOff - 1u) & ~(alignOff - 1u);
                size_t needBytes = it.testBlit ? (size_t(stride) * it.h + 64) : 0;
                if (nextUsedY > rtH || alignedOff + needBytes > blitReadBuf.length) break;
                xOffs.push_back(ix);
                yOffs.push_back(iy);
                curX = nextX; curY = nextY; shelfH = nextShelf; usedY = nextUsedY;
                bOffs.push_back(alignedOff);
                bPitches.push_back(bp);
                blitOffset = alignedOff + needBytes;
                ++end;
            }
            if (end == idx) break;

            @autoreleasepool {
                id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                if (usedY > 0) {
                    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = sampleRT;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:gpu.samplePipe];
                    for (size_t k = idx; k < end; ++k) {
                        const auto& it = items[k];
                        if (!it.testSample || !it.tex) continue;
                        QuadUniforms u{it.w, it.h, xOffs[k - idx], yOffs[k - idx], rtW, rtH,
                                       kFormats[it.fid].isFloat ? 1u : 0u,
                                       it.unnormSampler ? 0u : 1u, it.mip, 0u};
                        id<MTLSamplerState> samp = it.customSampler
                            ? it.customSampler
                            : (it.unnormSampler ? gpu.sampNearestUnnorm
                                                : (it.mip > 0 ? gpu.sampMipNearest : gpu.sampNearestNorm));
                        [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
                        [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
                        [enc setFragmentTexture:it.tex atIndex:0];
                        [enc setFragmentSamplerState:samp atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    }
                    [enc endEncoding];
                }

                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                if (usedY > 0) {
                    [bl copyFromTexture:sampleRT sourceSlice:0 sourceLevel:0
                           sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(rtW, usedY, 1)
                               toBuffer:sampleRTBuf destinationOffset:0
                     destinationBytesPerRow:rtW * 8 destinationBytesPerImage:0];
                }
                for (size_t k = idx; k < end; ++k) {
                    const auto& it = items[k];
                    if (!it.testBlit || !it.tex) continue;
                    [bl copyFromTexture:it.tex sourceSlice:0 sourceLevel:it.mip
                           sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(it.w, it.h, 1)
                               toBuffer:blitReadBuf destinationOffset:bOffs[k - idx]
                     destinationBytesPerRow:bPitches[k - idx] destinationBytesPerImage:0];
                }
                [bl endEncoding];
                [cb commit];
                [cb waitUntilCompleted];

                if (cb.status != MTLCommandBufferStatusCompleted) {
                    FailureRec f{};
                    f.path = ps.name; f.fmt = kFormats[items[idx].fid].name;
                    f.w = items[idx].w; f.h = items[idx].h; f.bpr = items[idx].writeBpr;
                    f.readMode = "cb_error";
                    f.note = cb.error ? cb.error.localizedDescription.UTF8String : "command_buffer_failed";
                    recordFail(ps, f);
                    idx = end;
                    continue;
                }

                const uint16_t* rtRaw = (const uint16_t*)sampleRTBuf.contents;
                const uint8_t* blRaw = (const uint8_t*)blitReadBuf.contents;
                std::vector<Pixel4> got;

                for (size_t k = idx; k < end; ++k) {
                    const auto& it = items[k];
                    if (!it.tex) { recordSkip(ps); continue; }
                    got.resize(size_t(it.w) * it.h);
                    const bool deepDiag = (ps.fail < 120); // cap deep solver if a path fails all widths

                    if (it.testSample) {
                        uint32_t x0 = xOffs[k - idx], y0 = yOffs[k - idx];
                        for (uint32_t y = 0; y < it.h; ++y) {
                            const uint16_t* row = rtRaw + (size_t(y0 + y) * rtW + x0) * 4;
                            for (uint32_t x = 0; x < it.w; ++x)
                                for (int c = 0; c < 4; ++c) got[size_t(y) * it.w + x].c[c] = f16_to_float(row[x * 4 + c]);
                        }
                        FailureRec fail;
                        if (verify_pixels(it.fid, it.w, it.h, it.writeBpr, it.salt, got, ps.name,
                                          it.note.empty() ? "sample" : ("sample:" + it.note), fail, deepDiag))
                            recordPass(ps);
                        else
                            recordFail(ps, fail);
                    }

                    if (it.testBlit) {
                        uint32_t bpp = kFormats[it.fid].bpp;
                        uint32_t stride = bPitches[k - idx] ? bPitches[k - idx] : (it.w * bpp);
                        const uint8_t* base = blRaw + bOffs[k - idx];
                        for (uint32_t y = 0; y < it.h; ++y) {
                            const uint8_t* row = base + size_t(y) * stride;
                            for (uint32_t x = 0; x < it.w; ++x)
                                got[size_t(y) * it.w + x] = decode_texel_bytes(it.fid, row + size_t(x) * bpp);
                        }
                        FailureRec fail;
                        if (verify_pixels(it.fid, it.w, it.h, it.writeBpr, it.salt, got, ps.name,
                                          it.note.empty() ? "blit" : ("blit:" + it.note), fail, deepDiag))
                            recordPass(ps);
                        else
                            recordFail(ps, fail);
                    }

                    if (it.testGetBytes) {
                        uint32_t bpp = kFormats[it.fid].bpp;
                        uint32_t gbBpr = it.w * bpp + 3u;
                        std::vector<uint8_t> tmp(size_t(gbBpr) * it.h, 0xCC);
                        [it.tex getBytes:tmp.data() bytesPerRow:gbBpr
                              fromRegion:MTLRegionMake2D(0, 0, it.w, it.h) mipmapLevel:it.mip];
                        for (uint32_t y = 0; y < it.h; ++y) {
                            const uint8_t* row = tmp.data() + size_t(y) * gbBpr;
                            for (uint32_t x = 0; x < it.w; ++x)
                                got[size_t(y) * it.w + x] = decode_texel_bytes(it.fid, row + size_t(x) * bpp);
                        }
                        FailureRec fail;
                        if (verify_pixels(it.fid, it.w, it.h, it.writeBpr, it.salt, got, ps.name, "getBytes", fail, deepDiag))
                            recordPass(ps);
                        else
                            recordFail(ps, fail);
                    }
                }
            }
            idx = end;
        }
    }
};

static std::vector<uint32_t> build_widths() {
    std::vector<uint32_t> ws;
    for (uint32_t w = 1; w <= 80; ++w) ws.push_back(w);
    for (uint32_t w = 600; w <= 760; ++w) ws.push_back(w);
    return ws;
}

static IOSurfaceRef make_iosurface(uint32_t w, uint32_t h, uint32_t bpp, uint32_t explicitBpr, bool global) {
    NSMutableDictionary* d = [NSMutableDictionary dictionary];
    d[(id)kIOSurfaceWidth] = @(w);
    d[(id)kIOSurfaceHeight] = @(h);
    d[(id)kIOSurfaceBytesPerElement] = @(bpp);
    if (explicitBpr > 0) {
        d[(id)kIOSurfaceBytesPerRow] = @(explicitBpr);
        d[(id)kIOSurfaceAllocSize] = @(size_t(explicitBpr) * h);
    }
    if (global) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        d[(id)kIOSurfaceIsGlobal] = @YES;
#pragma clang diagnostic pop
    }
    return IOSurfaceCreate((__bridge CFDictionaryRef)d);
}

enum RenderWriteMode { RW_SYSMEM, RW_SYSMEM_LOAD, RW_GMEM, RW_MSAA_RESOLVE };

// Batched MRT render pass: renders 2 or 3 formats of the SAME (w, h) in ONE render pass!
struct MrtTarget {
    uint32_t group = 0;
    uint32_t w = 0, h = 0;
    id<MTLTexture> tex[3]{};
    uint32_t salts[3]{};
};

static bool gpu_render_mrt_batch(GpuCtx& gpu, const std::vector<MrtTarget>& targets, RenderWriteMode mode) {
    if (targets.empty()) return true;
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
        for (const auto& t : targets) {
            const auto& grp = kMrtGroups[t.group];
            MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            if (mode == RW_MSAA_RESOLVE && gpu.msaaCount > 1) {
                for (uint32_t c = 0; c < grp.count; ++c) {
                    MTLTextureDescriptor* md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[grp.fmts[c]].mtl
                                                                                                  width:t.w height:t.h mipmapped:NO];
                    md.textureType = MTLTextureType2DMultisample;
                    md.sampleCount = gpu.msaaCount;
                    md.usage = MTLTextureUsageRenderTarget;
                    md.storageMode = MTLStorageModePrivate;
                    rpd.colorAttachments[c].texture = [gpu.dev newTextureWithDescriptor:md];
                    rpd.colorAttachments[c].resolveTexture = t.tex[c];
                    rpd.colorAttachments[c].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[c].storeAction = MTLStoreActionMultisampleResolve;
                }
            } else {
                for (uint32_t c = 0; c < grp.count; ++c) {
                    rpd.colorAttachments[c].texture = t.tex[c];
                    rpd.colorAttachments[c].loadAction = (mode == RW_SYSMEM_LOAD) ? MTLLoadActionLoad : MTLLoadActionClear;
                    rpd.colorAttachments[c].storeAction = MTLStoreActionStore;
                }
                if (mode == RW_GMEM) {
                    MTLTextureDescriptor* dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                                  width:t.w height:t.h mipmapped:NO];
                    dd.usage = MTLTextureUsageRenderTarget;
                    dd.storageMode = MTLStorageModePrivate;
                    rpd.depthAttachment.texture = [gpu.dev newTextureWithDescriptor:dd];
                    rpd.depthAttachment.loadAction = MTLLoadActionClear;
                    rpd.depthAttachment.clearDepth = 1.0;
                    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
                }
            }
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            if (mode == RW_MSAA_RESOLVE && gpu.msaaCount > 1)
                [enc setRenderPipelineState:gpu.mrtGenMsaa[t.group]];
            else if (mode == RW_GMEM) {
                [enc setRenderPipelineState:gpu.mrtGenDepth[t.group]];
                [enc setDepthStencilState:gpu.depthAlways];
            } else {
                [enc setRenderPipelineState:gpu.mrtGen[t.group]];
            }
            MrtGenUniforms u{uint32_t(grp.fmts[0]), uint32_t(grp.fmts[1]), uint32_t(grp.fmts[2]), 0,
                             t.salts[0], t.salts[1], t.salts[2], 0};
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
            const uint32_t draws = (mode == RW_GMEM) ? 5u : 1u;
            for (uint32_t d = 0; d < draws; ++d)
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        return cb.status == MTLCommandBufferStatusCompleted;
    }
}

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc >= 2 && strcmp(argv[1], "--child") == 0)
            return run_child_worker();

        std::string outDir = ".";
        bool quick = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) outDir = argv[++i];
            else if (strcmp(argv[i], "--quick") == 0) quick = true;
        }
        mkdir(outDir.c_str(), 0755);

        const double tStart = now_sec();
        GpuCtx gpu;
        if (!gpu.init()) return 1;

        {
            std::string p = outDir + "/alignments.txt";
            FILE* af = fopen(p.c_str(), "w");
            if (af) {
                fprintf(af, "device: %s\n", gpu.dev.name.UTF8String);
                if ([gpu.dev respondsToSelector:@selector(deviceLinearTextureAlignmentBytes)])
                    fprintf(af, "deviceLinearTextureAlignmentBytes: %lu\n",
                            (unsigned long)[(id)gpu.dev deviceLinearTextureAlignmentBytes]);
                if ([gpu.dev respondsToSelector:@selector(deviceLinearReadOnlyTextureAlignmentBytes)])
                    fprintf(af, "deviceLinearReadOnlyTextureAlignmentBytes: %lu\n",
                            (unsigned long)[(id)gpu.dev deviceLinearReadOnlyTextureAlignmentBytes]);
                if ([gpu.dev respondsToSelector:@selector(iosurfaceTextureAlignmentBytes)])
                    fprintf(af, "iosurfaceTextureAlignmentBytes: %lu\n",
                            (unsigned long)[(id)gpu.dev iosurfaceTextureAlignmentBytes]);
                if ([gpu.dev respondsToSelector:@selector(iosurfaceReadOnlyTextureAlignmentBytes)])
                    fprintf(af, "iosurfaceReadOnlyTextureAlignmentBytes: %lu\n",
                            (unsigned long)[(id)gpu.dev iosurfaceReadOnlyTextureAlignmentBytes]);
                for (uint32_t i = 0; i < FMT_COUNT; ++i) {
                    NSUInteger mla = [gpu.dev minimumLinearTextureAlignmentForPixelFormat:kFormats[i].mtl];
                    NSUInteger mtba = [gpu.dev minimumTextureBufferAlignmentForPixelFormat:kFormats[i].mtl];
                    IOSurfaceRef s = make_iosurface(17, 5, kFormats[i].bpp, 0, false);
                    size_t iosDef = s ? IOSurfaceGetBytesPerRow(s) : 0;
                    if (s) CFRelease(s);
                    NSUInteger req683 = 0;
                    if ([gpu.dev respondsToSelector:@selector(requiredLinearTextureBytesPerRowForDescriptor:)]) {
                        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[i].mtl
                                                                                                     width:683 height:17 mipmapped:NO];
                        req683 = [(id)gpu.dev requiredLinearTextureBytesPerRowForDescriptor:d];
                    }
                    fprintf(af, "%-8s bpp=%u minLinAlign=%3lu minTexBufAlign=%3lu iosDefBpr17=%3zu reqBpr683=%lu\n",
                            kFormats[i].name, kFormats[i].bpp, (unsigned long)mla, (unsigned long)mtba,
                            iosDef, (unsigned long)req683);
                }
                fprintf(af, "%-8s bpp=16 minLinAlign=%3lu\n", "RGBA32F",
                        (unsigned long)[gpu.dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA32Float]);
                fclose(af);
            }
        }

        Runner runner(gpu);
        const std::vector<uint32_t> allWidths = build_widths();
        const std::vector<uint32_t> widths = quick ? std::vector<uint32_t>{1, 15, 16, 17, 63, 64, 65, 683, 704} : allWidths;
        const std::vector<uint32_t> heights = quick ? std::vector<uint32_t>{5, 17} : std::vector<uint32_t>{5, 17, 33};
        const std::vector<uint32_t> heights2 = quick ? std::vector<uint32_t>{5} : std::vector<uint32_t>{5, 17};

        auto runPath = [&](const char* name, auto&& fn) {
            PathStats ps;
            ps.name = name;
            double t0 = now_sec();
            fn(ps);
            ps.sec = now_sec() - t0;
            printf("[%-24s] pass=%6llu fail=%5llu skip=%4llu (%.2fs)\n",
                   name, (unsigned long long)ps.pass, (unsigned long long)ps.fail,
                   (unsigned long long)ps.skip, ps.sec);
            fflush(stdout);
            runner.stats.push_back(std::move(ps));
        };

        // 1a. newTextureWithDescriptor: linear (allowGPUOptimizedContents = NO) CPU replaceRegion
        runPath("tex_linear_cpu", [&](PathStats& ps) {
            for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                for (uint32_t h : heights) {
                    for (size_t off = 0; off < widths.size(); off += 60) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                uint32_t w = widths[i], bpp = kFormats[fi].bpp;
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w height:h mipmapped:NO];
                                td.storageMode = MTLStorageModeShared;
                                td.allowGPUOptimizedContents = NO;
                                td.usage = MTLTextureUsageShaderRead;
                                id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td];
                                if (!tex) { runner.recordSkip(ps); continue; }
                                uint32_t salt = 100u + fi * 10u + h;
                                std::vector<uint8_t> src(size_t(w) * bpp * h);
                                fill_pattern(FmtId(fi), src.data(), w, h, w * bpp, salt);
                                [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:src.data() bytesPerRow:w * bpp];
                                SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w; it.h = h; it.salt = salt;
                                it.testGetBytes = (h == 5);
                                batch.push_back(it);
                            }
                            runner.verifyBatch(ps, batch);
                        }
                    }
                }
            }
        });

        // 1b. newTextureWithDescriptor: optimized/UBWC (allowGPUOptimizedContents = YES) CPU replaceRegion
        runPath("tex_opt_ubwc_cpu", [&](PathStats& ps) {
            for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                for (uint32_t h : heights) {
                    for (size_t off = 0; off < widths.size(); off += 60) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                uint32_t w = widths[i], bpp = kFormats[fi].bpp;
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w height:h mipmapped:NO];
                                td.storageMode = MTLStorageModeShared;
                                td.allowGPUOptimizedContents = YES;
                                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                                id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td];
                                if (!tex) { runner.recordSkip(ps); continue; }
                                uint32_t salt = 200u + fi * 10u + h;
                                uint32_t srcBpr = w * bpp + 3u;
                                std::vector<uint8_t> src(size_t(srcBpr) * h, 0xAA);
                                fill_pattern(FmtId(fi), src.data(), w, h, srcBpr, salt);
                                [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:src.data() bytesPerRow:srcBpr];
                                SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w; it.h = h; it.salt = salt;
                                it.testGetBytes = (h == 17);
                                batch.push_back(it);
                            }
                            runner.verifyBatch(ps, batch);
                        }
                    }
                }
            }
        });

        // 1c/1d/1e. GPU MRT render paths: SYSMEM, GMEM (depth + 5 draws), MSAA resolve
        auto runGpuTex = [&](const char* name, RenderWriteMode rwm, const std::vector<uint32_t>& hs) {
            runPath(name, [&](PathStats& ps) {
                for (uint32_t h : hs) {
                    for (uint32_t g = 0; g < 3; ++g) {
                        const auto& grp = kMrtGroups[g];
                        for (size_t off = 0; off < widths.size(); off += 20) {
                            @autoreleasepool {
                                std::vector<MrtTarget> mrtBatch;
                                std::vector<SweepItem> verifyItems;
                                for (size_t i = off; i < std::min(widths.size(), off + 20); ++i) {
                                    uint32_t w = widths[i];
                                    MrtTarget mt; mt.group = g; mt.w = w; mt.h = h;
                                    bool ok = true;
                                    for (uint32_t c = 0; c < grp.count; ++c) {
                                        FmtId fi = grp.fmts[c];
                                        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                                      width:w height:h mipmapped:NO];
                                        td.storageMode = MTLStorageModePrivate;
                                        td.allowGPUOptimizedContents = (h == 17 || rwm == RW_SYSMEM) ? YES : NO;
                                        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                                        mt.tex[c] = [gpu.dev newTextureWithDescriptor:td];
                                        mt.salts[c] = 300u + uint32_t(rwm) * 30u + uint32_t(fi) + h;
                                        if (!mt.tex[c]) { ok = false; runner.recordSkip(ps); break; }
                                    }
                                    if (!ok) continue;
                                    mrtBatch.push_back(mt);
                                    for (uint32_t c = 0; c < grp.count; ++c) {
                                        SweepItem it;
                                        it.tex = mt.tex[c]; it.fid = grp.fmts[c]; it.w = w; it.h = h; it.salt = mt.salts[c];
                                        it.note = (h == 17 || rwm == RW_SYSMEM) ? "opt" : "lin";
                                        verifyItems.push_back(it);
                                    }
                                }
                                if (gpu_render_mrt_batch(gpu, mrtBatch, rwm))
                                    runner.verifyBatch(ps, verifyItems);
                                else if (!verifyItems.empty()) {
                                    FailureRec f{}; f.path = ps.name; f.fmt = kFormats[verifyItems[0].fid].name;
                                    f.w = verifyItems[0].w; f.h = h; f.readMode = "render_cb_fail";
                                    runner.recordFail(ps, f);
                                }
                            }
                        }
                    }
                }
            });
        };
        const std::vector<uint32_t> heights1 = {17u};
        runGpuTex("tex_gpu_sysmem",   RW_SYSMEM,       heights2);
        runGpuTex("tex_gpu_gmem",     RW_GMEM,         heights1);
        runGpuTex("tex_msaa_resolve", RW_MSAA_RESOLVE, heights1);

        // 2. IOSurface CPU paths (default, min16 + replaceRegion/getBytes, min64, above-min)
        auto runIOSurfCpu = [&](const char* name, int pitchMode, const std::vector<uint32_t>& hs) {
            runPath(name, [&](PathStats& ps) {
                for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                    uint32_t bpp = kFormats[fi].bpp;
                    uint32_t mla = uint32_t(gpu.minLinAlign[fi]);
                    for (uint32_t h : hs) {
                        for (size_t off = 0; off < widths.size(); off += 60) {
                            @autoreleasepool {
                                std::vector<SweepItem> batch;
                                std::vector<IOSurfaceRef> surfs;
                                for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                    uint32_t w = widths[i];
                                    uint32_t reqBpr = 0;
                                    if (pitchMode == 1) reqBpr = align_up(w * bpp, 16u);
                                    else if (pitchMode == 2) reqBpr = align_up(w * bpp, 64u);
                                    else if (pitchMode == 3) reqBpr = align_up(w * bpp, mla) + 64u;
                                    IOSurfaceRef s = make_iosurface(w, h, bpp, reqBpr, false);
                                    if (!s) { runner.recordSkip(ps); continue; }
                                    uint32_t abpr = uint32_t(IOSurfaceGetBytesPerRow(s));
                                    uint32_t salt = 400u + uint32_t(pitchMode) * 20u + fi;
                                    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                                  width:w height:h mipmapped:NO];
                                    td.usage = MTLTextureUsageShaderRead;
                                    id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td iosurface:s plane:0];
                                    if (!tex) { CFRelease(s); runner.recordSkip(ps); continue; }
                                    const bool useReplace = (pitchMode == 1 && (i & 1u));
                                    if (useReplace) {
                                        uint32_t srcBpr = w * bpp + 3u;
                                        std::vector<uint8_t> src(size_t(srcBpr) * h, 0x77);
                                        fill_pattern(FmtId(fi), src.data(), w, h, srcBpr, salt);
                                        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:src.data() bytesPerRow:srcBpr];
                                    } else {
                                        IOSurfaceLock(s, 0, nullptr);
                                        fill_pattern(FmtId(fi), (uint8_t*)IOSurfaceGetBaseAddress(s), w, h, abpr, salt);
                                        IOSurfaceUnlock(s, 0, nullptr);
                                    }
                                    surfs.push_back(s);
                                    SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w; it.h = h;
                                    it.salt = salt; it.writeBpr = abpr;
                                    it.testGetBytes = (pitchMode == 1 && h == 17);
                                    batch.push_back(it);
                                }
                                runner.verifyBatch(ps, batch);
                                for (IOSurfaceRef s : surfs) CFRelease(s);
                            }
                        }
                    }
                }
            });
        };
        runIOSurfCpu("iosurf_def_cpu",   0, heights1);
        runIOSurfCpu("iosurf_min16_cpu", 1, heights2);
        runIOSurfCpu("iosurf_min64_cpu", 2, heights1);
        runIOSurfCpu("iosurf_above_cpu", 3, heights1);

        // 2b. IOSurface GPU MRT write paths (min16 SYSMEM, min64 SYSMEM, min64 LOAD, min16 GMEM)
        auto runIOSurfGpu = [&](const char* name, uint32_t alignB, RenderWriteMode rwm) {
            runPath(name, [&](PathStats& ps) {
                uint32_t h = 17;
                for (uint32_t g = 0; g < 3; ++g) {
                    const auto& grp = kMrtGroups[g];
                    for (size_t off = 0; off < widths.size(); off += 20) {
                        @autoreleasepool {
                            std::vector<MrtTarget> mrtBatch;
                            std::vector<SweepItem> verifyItems;
                            std::vector<IOSurfaceRef> surfs;
                            for (size_t i = off; i < std::min(widths.size(), off + 20); ++i) {
                                uint32_t w = widths[i];
                                MrtTarget mt; mt.group = g; mt.w = w; mt.h = h;
                                IOSurfaceRef localS[3]{};
                                uint32_t abprs[3]{};
                                bool ok = true;
                                for (uint32_t c = 0; c < grp.count; ++c) {
                                    FmtId fi = grp.fmts[c];
                                    uint32_t bpp = kFormats[fi].bpp;
                                    localS[c] = make_iosurface(w, h, bpp, align_up(w * bpp, alignB), false);
                                    if (!localS[c]) { ok = false; break; }
                                    abprs[c] = uint32_t(IOSurfaceGetBytesPerRow(localS[c]));
                                    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                                  width:w height:h mipmapped:NO];
                                    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                                    mt.tex[c] = [gpu.dev newTextureWithDescriptor:td iosurface:localS[c] plane:0];
                                    mt.salts[c] = 440u + alignB + uint32_t(rwm) * 10u + uint32_t(fi);
                                    if (!mt.tex[c]) { ok = false; break; }
                                }
                                if (!ok) {
                                    for (uint32_t c = 0; c < grp.count; ++c) if (localS[c]) CFRelease(localS[c]);
                                    runner.recordSkip(ps); continue;
                                }
                                mrtBatch.push_back(mt);
                                for (uint32_t c = 0; c < grp.count; ++c) {
                                    surfs.push_back(localS[c]);
                                    SweepItem it; it.tex = mt.tex[c]; it.fid = grp.fmts[c]; it.w = w; it.h = h;
                                    it.salt = mt.salts[c]; it.writeBpr = abprs[c];
                                    verifyItems.push_back(it);
                                }
                            }
                            if (gpu_render_mrt_batch(gpu, mrtBatch, rwm)) {
                                runner.verifyBatch(ps, verifyItems);
                                std::vector<Pixel4> got;
                                for (size_t k = 0; k < verifyItems.size(); ++k) {
                                    const auto& it = verifyItems[k];
                                    uint32_t bpp = kFormats[it.fid].bpp;
                                    IOSurfaceLock(surfs[k], kIOSurfaceLockReadOnly, nullptr);
                                    const uint8_t* base = (const uint8_t*)IOSurfaceGetBaseAddress(surfs[k]);
                                    uint32_t bpr = uint32_t(IOSurfaceGetBytesPerRow(surfs[k]));
                                    got.resize(size_t(it.w) * it.h);
                                    for (uint32_t y = 0; y < it.h; ++y)
                                        for (uint32_t x = 0; x < it.w; ++x)
                                            got[size_t(y) * it.w + x] = decode_texel_bytes(it.fid, base + size_t(y) * bpr + size_t(x) * bpp);
                                    IOSurfaceUnlock(surfs[k], kIOSurfaceLockReadOnly, nullptr);
                                    FailureRec fail;
                                    if (verify_pixels(it.fid, it.w, it.h, bpr, it.salt, got, ps.name, "iosurface_cpu", fail, ps.fail < 120))
                                        runner.recordPass(ps);
                                    else
                                        runner.recordFail(ps, fail);
                                }
                            } else if (!verifyItems.empty()) {
                                FailureRec f{}; f.path = ps.name; f.fmt = kFormats[verifyItems[0].fid].name;
                                f.w = verifyItems[0].w; f.h = h; f.readMode = "render_cb_fail";
                                runner.recordFail(ps, f);
                            }
                            for (IOSurfaceRef s : surfs) CFRelease(s);
                        }
                    }
                }
            });
        };
        runIOSurfGpu("iosurf_min16_gpu",      16, RW_SYSMEM);
        runIOSurfGpu("iosurf_min64_gpu",      64, RW_SYSMEM);
        runIOSurfGpu("iosurf_min64_load_gpu", 64, RW_SYSMEM_LOAD);
        runIOSurfGpu("iosurf_min16_gmem",     16, RW_GMEM);

        // 2c. Planar 420v IOSurface (plane 0 = R8, plane 1 = RG8 with nonzero offset!)
        runPath("iosurf_planar_420v", [&](PathStats& ps) {
            for (size_t off = 0; off < widths.size(); off += 60) {
                @autoreleasepool {
                    std::vector<SweepItem> batch;
                    std::vector<IOSurfaceRef> surfs;
                    for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                        uint32_t w = widths[i];
                        if (w < 2 || (w & 1u)) continue;
                        uint32_t h = 16, w1 = w / 2, h1 = h / 2;
                        uint32_t bpr0 = align_up(w, (i % 2 == 0) ? 16u : 64u);
                        uint32_t bpr1 = align_up(w1 * 2u, (i % 2 == 0) ? 16u : 64u);
                        size_t sz0 = size_t(bpr0) * h;
                        size_t off1 = (sz0 + 63u) & ~size_t(63u);
                        size_t sz1 = size_t(bpr1) * h1;
                        NSDictionary* p0 = @{
                            (id)kIOSurfacePlaneWidth: @(w), (id)kIOSurfacePlaneHeight: @(h),
                            (id)kIOSurfacePlaneBytesPerElement: @1, (id)kIOSurfacePlaneBytesPerRow: @(bpr0),
                            (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(sz0),
                        };
                        NSDictionary* p1 = @{
                            (id)kIOSurfacePlaneWidth: @(w1), (id)kIOSurfacePlaneHeight: @(h1),
                            (id)kIOSurfacePlaneBytesPerElement: @2, (id)kIOSurfacePlaneBytesPerRow: @(bpr1),
                            (id)kIOSurfacePlaneOffset: @(off1), (id)kIOSurfacePlaneSize: @(sz1),
                        };
                        NSDictionary* props = @{
                            (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
                            (id)kIOSurfacePixelFormat: @((uint32_t)'420v'),
                            (id)kIOSurfacePlaneInfo: @[p0, p1],
                            (id)kIOSurfaceAllocSize: @(off1 + sz1),
                        };
                        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
                        if (!s) { runner.recordSkip(ps); continue; }
                        IOSurfaceLock(s, 0, nullptr);
                        uint32_t abpr0 = uint32_t(IOSurfaceGetBytesPerRowOfPlane(s, 0));
                        uint32_t abpr1 = uint32_t(IOSurfaceGetBytesPerRowOfPlane(s, 1));
                        fill_pattern(FMT_R8,  (uint8_t*)IOSurfaceGetBaseAddressOfPlane(s, 0), w,  h,  abpr0, 480u);
                        fill_pattern(FMT_RG8, (uint8_t*)IOSurfaceGetBaseAddressOfPlane(s, 1), w1, h1, abpr1, 481u);
                        IOSurfaceUnlock(s, 0, nullptr);
                        MTLTextureDescriptor* d0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:w height:h mipmapped:NO];
                        d0.usage = MTLTextureUsageShaderRead;
                        id<MTLTexture> t0 = [gpu.dev newTextureWithDescriptor:d0 iosurface:s plane:0];
                        MTLTextureDescriptor* d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:w1 height:h1 mipmapped:NO];
                        d1.usage = MTLTextureUsageShaderRead;
                        id<MTLTexture> t1 = [gpu.dev newTextureWithDescriptor:d1 iosurface:s plane:1];
                        if (!t0 || !t1) { CFRelease(s); runner.recordSkip(ps); continue; }
                        surfs.push_back(s);
                        SweepItem it0; it0.tex = t0; it0.fid = FMT_R8; it0.w = w; it0.h = h; it0.salt = 480u; it0.writeBpr = abpr0; it0.note = "p0";
                        SweepItem it1; it1.tex = t1; it1.fid = FMT_RG8; it1.w = w1; it1.h = h1; it1.salt = 481u; it1.writeBpr = abpr1; it1.note = "p1";
                        batch.push_back(it0); batch.push_back(it1);
                    }
                    runner.verifyBatch(ps, batch);
                    for (IOSurfaceRef s : surfs) CFRelease(s);
                }
            }
        });

        // 2d. Framebuffer fetch ([[color(0..k-1)]] -> color(k..2k-1)) in SYSMEM, GMEM, and IOSurface min16
        runPath("fbf_input_att", [&](PathStats& ps) {
            for (int mode = 0; mode < 3; ++mode) {
                for (uint32_t g = 0; g < 3; ++g) {
                    if (!gpu.fbfGen[g] || !gpu.fbfCopy[g]) { runner.recordSkip(ps); continue; }
                    const auto& grp = kMrtGroups[g];
                    for (size_t off = 0; off < widths.size(); off += 18) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            std::vector<IOSurfaceRef> surfs;
                            id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                            for (size_t i = off; i < std::min(widths.size(), off + 18); ++i) {
                                uint32_t w = widths[i], h = 17;
                                MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                                id<MTLTexture> dstTex[3]{};
                                uint32_t wbprs[3]{};
                                uint32_t salts[3]{};
                                bool ok = true;
                                for (uint32_t c = 0; c < grp.count; ++c) {
                                    FmtId fi = grp.fmts[c];
                                    uint32_t bpp = kFormats[fi].bpp;
                                    salts[c] = 490u + uint32_t(mode) * 10u + uint32_t(fi);
                                    id<MTLTexture> c0 = nil;
                                    if (mode == 2) {
                                        IOSurfaceRef s = make_iosurface(w, h, bpp, align_up(w * bpp, 16u), false);
                                        if (!s) { ok = false; break; }
                                        wbprs[c] = uint32_t(IOSurfaceGetBytesPerRow(s));
                                        MTLTextureDescriptor* d0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl width:w height:h mipmapped:NO];
                                        d0.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                                        c0 = [gpu.dev newTextureWithDescriptor:d0 iosurface:s plane:0];
                                        if (c0) surfs.push_back(s); else { CFRelease(s); ok = false; break; }
                                    } else {
                                        MTLTextureDescriptor* d0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl width:w height:h mipmapped:NO];
                                        d0.storageMode = MTLStorageModePrivate; d0.allowGPUOptimizedContents = YES;
                                        d0.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                                        c0 = [gpu.dev newTextureWithDescriptor:d0];
                                    }
                                    MTLTextureDescriptor* d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl width:w height:h mipmapped:NO];
                                    d1.storageMode = MTLStorageModePrivate; d1.allowGPUOptimizedContents = NO;
                                    d1.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                                    dstTex[c] = [gpu.dev newTextureWithDescriptor:d1];
                                    if (!c0 || !dstTex[c]) { ok = false; break; }
                                    rpd.colorAttachments[c].texture = c0;
                                    rpd.colorAttachments[c].loadAction = MTLLoadActionClear;
                                    rpd.colorAttachments[c].storeAction = MTLStoreActionStore;
                                    rpd.colorAttachments[grp.count + c].texture = dstTex[c];
                                    rpd.colorAttachments[grp.count + c].loadAction = MTLLoadActionClear;
                                    rpd.colorAttachments[grp.count + c].storeAction = MTLStoreActionStore;
                                }
                                if (!ok) { runner.recordSkip(ps); continue; }
                                bool useGmem = (mode == 1);
                                if (useGmem) {
                                    MTLTextureDescriptor* dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:w height:h mipmapped:NO];
                                    dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
                                    rpd.depthAttachment.texture = [gpu.dev newTextureWithDescriptor:dd];
                                    rpd.depthAttachment.loadAction = MTLLoadActionClear;
                                    rpd.depthAttachment.clearDepth = 1.0;
                                    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
                                }
                                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                                [enc setRenderPipelineState:(useGmem ? gpu.fbfGenDepth[g] : gpu.fbfGen[g])];
                                if (useGmem) [enc setDepthStencilState:gpu.depthAlways];
                                MrtGenUniforms u{uint32_t(grp.fmts[0]), uint32_t(grp.fmts[1]), uint32_t(grp.fmts[2]), 0,
                                                 salts[0], salts[1], salts[2], 0};
                                [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
                                for (int d = 0; d < (useGmem ? 4 : 1); ++d)
                                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                                [enc setRenderPipelineState:(useGmem ? gpu.fbfCopyDepth[g] : gpu.fbfCopy[g])];
                                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                                [enc endEncoding];
                                for (uint32_t c = 0; c < grp.count; ++c) {
                                    SweepItem it; it.tex = dstTex[c]; it.fid = grp.fmts[c]; it.w = w; it.h = h;
                                    it.salt = salts[c]; it.writeBpr = wbprs[c];
                                    it.note = (mode == 0) ? "sysmem" : (mode == 1) ? "gmem" : "ios16";
                                    batch.push_back(it);
                                }
                            }
                            [cb commit];
                            [cb waitUntilCompleted];
                            if (cb.status == MTLCommandBufferStatusCompleted)
                                runner.verifyBatch(ps, batch);
                            else if (!batch.empty()) {
                                FailureRec f{}; f.path = ps.name; f.fmt = kFormats[batch[0].fid].name;
                                f.w = batch[0].w; f.h = 17; f.readMode = batch[0].note;
                                f.note = cb.error ? cb.error.localizedDescription.UTF8String : "cb_failed";
                                runner.recordFail(ps, f);
                            }
                            for (IOSurfaceRef s : surfs) CFRelease(s);
                        }
                    }
                }
            }
        });

        // 3. Buffer-backed textures: minAlign CPU, aboveMin+nonzeroOffset CPU, minAlign GPU MRT, sub16 repack CPU
        auto runBufTexCpu = [&](const char* name, int mode, const std::vector<uint32_t>& hs) {
            runPath(name, [&](PathStats& ps) {
                for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                    uint32_t bpp = kFormats[fi].bpp;
                    uint32_t mla = uint32_t(gpu.minLinAlign[fi]);
                    for (uint32_t h : hs) {
                        for (size_t off = 0; off < widths.size(); off += 60) {
                            @autoreleasepool {
                                std::vector<SweepItem> batch;
                                for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                    uint32_t w = widths[i];
                                    uint32_t boff = (mode == 1) ? mla : 0u;
                                    uint32_t bpr = (mode == 2) ? align_up(w * bpp, 16u)
                                                 : (mode == 1) ? (align_up(w * bpp, mla) + mla)
                                                               : align_up(w * bpp, mla);
                                    if (mode == 2 && bpr % mla == 0) continue;
                                    size_t total = size_t(boff) + size_t(bpr) * h;
                                    id<MTLBuffer> buf = [gpu.dev newBufferWithLength:total options:MTLResourceStorageModeShared];
                                    if (!buf) { runner.recordSkip(ps); continue; }
                                    uint32_t salt = 500u + uint32_t(mode) * 20u + fi;
                                    memset(buf.contents, 0xEE, total);
                                    fill_pattern(FmtId(fi), (uint8_t*)buf.contents + boff, w, h, bpr, salt);
                                    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                                  width:w height:h mipmapped:NO];
                                    td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
                                    id<MTLTexture> tex = [buf newTextureWithDescriptor:td offset:boff bytesPerRow:bpr];
                                    if (!tex) { runner.recordSkip(ps); continue; }
                                    SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w; it.h = h;
                                    it.salt = salt; it.writeBpr = bpr;
                                    batch.push_back(it);
                                }
                                runner.verifyBatch(ps, batch);
                            }
                        }
                    }
                }
            });
        };
        runBufTexCpu("buftex_min_cpu",   0, heights2);
        runBufTexCpu("buftex_above_cpu", 1, heights1);
        runBufTexCpu("buftex_sub16_cpu", 2, heights1);

        runPath("buftex_min_gpu", [&](PathStats& ps) {
            uint32_t h = 17;
            for (uint32_t g = 0; g < 3; ++g) {
                const auto& grp = kMrtGroups[g];
                for (size_t off = 0; off < widths.size(); off += 20) {
                    @autoreleasepool {
                        std::vector<MrtTarget> mrtBatch;
                        std::vector<SweepItem> verifyItems;
                        std::vector<id<MTLBuffer>> bufs;
                        for (size_t i = off; i < std::min(widths.size(), off + 20); ++i) {
                            uint32_t w = widths[i];
                            MrtTarget mt; mt.group = g; mt.w = w; mt.h = h;
                            id<MTLBuffer> localB[3]{};
                            uint32_t bprs[3]{};
                            bool ok = true;
                            for (uint32_t c = 0; c < grp.count; ++c) {
                                FmtId fi = grp.fmts[c];
                                uint32_t bpp = kFormats[fi].bpp;
                                uint32_t mla = uint32_t(gpu.minLinAlign[fi]);
                                bprs[c] = align_up(w * bpp, mla);
                                localB[c] = [gpu.dev newBufferWithLength:size_t(bprs[c]) * h options:MTLResourceStorageModeShared];
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w height:h mipmapped:NO];
                                td.storageMode = MTLStorageModeShared;
                                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                                mt.tex[c] = localB[c] ? [localB[c] newTextureWithDescriptor:td offset:0 bytesPerRow:bprs[c]] : nil;
                                mt.salts[c] = 560u + uint32_t(fi);
                                if (!mt.tex[c]) { ok = false; break; }
                            }
                            if (!ok) { runner.recordSkip(ps); continue; }
                            mrtBatch.push_back(mt);
                            for (uint32_t c = 0; c < grp.count; ++c) {
                                bufs.push_back(localB[c]);
                                SweepItem it; it.tex = mt.tex[c]; it.fid = grp.fmts[c]; it.w = w; it.h = h;
                                it.salt = mt.salts[c]; it.writeBpr = bprs[c];
                                verifyItems.push_back(it);
                            }
                        }
                        if (gpu_render_mrt_batch(gpu, mrtBatch, RW_SYSMEM)) {
                            runner.verifyBatch(ps, verifyItems);
                            std::vector<Pixel4> got;
                            for (size_t k = 0; k < verifyItems.size(); ++k) {
                                const auto& it = verifyItems[k];
                                uint32_t bpp = kFormats[it.fid].bpp;
                                const uint8_t* base = (const uint8_t*)bufs[k].contents;
                                got.resize(size_t(it.w) * it.h);
                                for (uint32_t y = 0; y < it.h; ++y)
                                    for (uint32_t x = 0; x < it.w; ++x)
                                        got[size_t(y) * it.w + x] = decode_texel_bytes(it.fid, base + size_t(y) * it.writeBpr + size_t(x) * bpp);
                                FailureRec fail;
                                if (verify_pixels(it.fid, it.w, it.h, it.writeBpr, it.salt, got, ps.name, "buf_cpu", fail, ps.fail < 120))
                                    runner.recordPass(ps);
                                else
                                    runner.recordFail(ps, fail);
                            }
                        }
                    }
                }
            }
        });

        // 3b. Tight A8 buffer-backed texture (exact logical_end without tail row padding -> exercises stage_a8!)
        runPath("a8_tight_buf", [&](PathStats& ps) {
            uint32_t mla = uint32_t(gpu.minLinAlign[FMT_A8]);
            for (int pm = 0; pm < 2; ++pm) {
                for (uint32_t h : heights2) {
                    for (size_t off = 0; off < widths.size(); off += 60) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                uint32_t w = widths[i];
                                uint32_t bpr = align_up(w, pm == 0 ? mla : 16u);
                                if (pm == 1 && bpr % mla == 0) continue;
                                uint32_t boff = (i % 2 == 0) ? 0u : mla;
                                // Exact logical end: (h-1)*bpr + w, no padding after last row's final byte!
                                size_t exactLen = size_t(boff) + size_t(h - 1) * bpr + w;
                                id<MTLBuffer> buf = [gpu.dev newBufferWithLength:exactLen options:MTLResourceStorageModeShared];
                                if (!buf) { runner.recordSkip(ps); continue; }
                                uint32_t salt = 580u + uint32_t(pm) * 10u + h;
                                memset(buf.contents, 0xCC, exactLen);
                                fill_pattern(FMT_A8, (uint8_t*)buf.contents + boff, w, h, bpr, salt);
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm
                                                                                                              width:w height:h mipmapped:NO];
                                td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
                                id<MTLTexture> tex = [buf newTextureWithDescriptor:td offset:boff bytesPerRow:bpr];
                                if (!tex) { runner.recordSkip(ps); continue; }
                                SweepItem it; it.tex = tex; it.fid = FMT_A8; it.w = w; it.h = h;
                                it.salt = salt; it.writeBpr = bpr; it.testGetBytes = (h == 5);
                                it.note = pm == 0 ? "mla" : "sub16";
                                batch.push_back(it);
                            }
                            runner.verifyBatch(ps, batch);
                        }
                    }
                }
            }
        });

        // 4. replaceRegion / getBytes edge cases (H=1 bpr=0, odd sub-rect origin (1,1))
        runPath("replace_getbytes_edge", [&](PathStats& ps) {
            for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                uint32_t bpp = kFormats[fi].bpp;
                for (size_t off = 0; off < widths.size(); off += 30) {
                    @autoreleasepool {
                        std::vector<SweepItem> batch;
                        for (size_t i = off; i < std::min(widths.size(), off + 30); ++i) {
                            uint32_t w = widths[i];
                            {
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w height:1 mipmapped:NO];
                                td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
                                id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td];
                                if (tex) {
                                    uint32_t salt = 600u + fi;
                                    std::vector<uint8_t> src(size_t(w) * bpp);
                                    fill_pattern(FmtId(fi), src.data(), w, 1, w * bpp, salt);
                                    [tex replaceRegion:MTLRegionMake2D(0, 0, w, 1) mipmapLevel:0 withBytes:src.data() bytesPerRow:0];
                                    std::vector<uint8_t> gb(size_t(w) * bpp, 0);
                                    [tex getBytes:gb.data() bytesPerRow:0 fromRegion:MTLRegionMake2D(0, 0, w, 1) mipmapLevel:0];
                                    std::vector<Pixel4> got(w);
                                    for (uint32_t x = 0; x < w; ++x) got[x] = decode_texel_bytes(FmtId(fi), gb.data() + size_t(x) * bpp);
                                    FailureRec fail;
                                    if (verify_pixels(FmtId(fi), w, 1, w * bpp, salt, got, ps.name, "getBytes_bpr0", fail, ps.fail < 120))
                                        runner.recordPass(ps);
                                    else runner.recordFail(ps, fail);
                                    SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w; it.h = 1; it.salt = salt;
                                    it.blitBprZero = true; it.note = "h1_bpr0";
                                    batch.push_back(it);
                                }
                            }
                            if (w >= 3) {
                                uint32_t tw = w, th = 7;
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:tw height:th mipmapped:NO];
                                td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageShaderRead;
                                id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td];
                                if (tex) {
                                    uint32_t salt = 620u + fi;
                                    std::vector<uint8_t> full(size_t(tw) * bpp * th);
                                    fill_pattern(FmtId(fi), full.data(), tw, th, tw * bpp, salt);
                                    [tex replaceRegion:MTLRegionMake2D(0, 0, tw, th) mipmapLevel:0 withBytes:full.data() bytesPerRow:tw * bpp];
                                    uint32_t sw = tw - 2, sh = th - 2, sbpr = sw * bpp + 5u;
                                    std::vector<uint8_t> sub(size_t(sbpr) * sh, 0x55);
                                    for (uint32_t y = 0; y < sh; ++y)
                                        for (uint32_t x = 0; x < sw; ++x)
                                            write_texel_bytes(FmtId(fi), sub.data() + size_t(y) * sbpr + size_t(x) * bpp, x + 1, y + 1, salt);
                                    [tex replaceRegion:MTLRegionMake2D(1, 1, sw, sh) mipmapLevel:0 withBytes:sub.data() bytesPerRow:sbpr];
                                    SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = tw; it.h = th; it.salt = salt;
                                    it.note = "subreg";
                                    batch.push_back(it);
                                }
                            }
                        }
                        runner.verifyBatch(ps, batch);
                    }
                }
            }
        });

        // 5. Blit buffer<->texture (bytesPerRow 0, tight W*B, unaligned W*B+B) + tex<->tex
        runPath("blit_buf_tex", [&](PathStats& ps) {
            id<MTLBuffer> upBuf = [gpu.dev newBufferWithLength:16u * 1024u * 1024u options:MTLResourceStorageModeShared];
            for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                uint32_t bpp = kFormats[fi].bpp;
                for (uint32_t h : std::vector<uint32_t>{1u, 5u, 17u}) {
                    for (size_t off = 0; off < widths.size(); off += 50) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                            size_t bufCur = 0;
                            for (size_t i = off; i < std::min(widths.size(), off + 50); ++i) {
                                uint32_t w = widths[i];
                                uint32_t upBpr = (h == 1) ? 0u : ((i % 2 == 0) ? (w * bpp) : (w * bpp + bpp));
                                uint32_t upStride = upBpr ? upBpr : (w * bpp);
                                bufCur = align_up(uint32_t(bufCur), upBpr == 0 ? 256u : std::max(bpp, 4u));
                                size_t need = size_t(upStride) * h;
                                if (bufCur + need > upBuf.length) break;
                                uint32_t salt = 700u + fi * 10u + h;
                                fill_pattern(FmtId(fi), (uint8_t*)upBuf.contents + bufCur, w, h, upStride, salt);
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w height:h mipmapped:NO];
                                td.storageMode = MTLStorageModePrivate;
                                td.allowGPUOptimizedContents = (i % 3 == 0) ? YES : NO;
                                td.usage = MTLTextureUsageShaderRead;
                                id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td];
                                if (!tex) { runner.recordSkip(ps); continue; }
                                [bl copyFromBuffer:upBuf sourceOffset:bufCur sourceBytesPerRow:upBpr sourceBytesPerImage:0
                                        sourceSize:MTLSizeMake(w, h, 1) toTexture:tex destinationSlice:0 destinationLevel:0
                                 destinationOrigin:MTLOriginMake(0, 0, 0)];
                                bufCur += need + 16;
                                id<MTLTexture> finalTex = tex;
                                if (i % 4 == 0) {
                                    td.allowGPUOptimizedContents = !td.allowGPUOptimizedContents;
                                    id<MTLTexture> tex2 = [gpu.dev newTextureWithDescriptor:td];
                                    if (tex2) {
                                        [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                                 sourceSize:MTLSizeMake(w, h, 1) toTexture:tex2 destinationSlice:0 destinationLevel:0
                                          destinationOrigin:MTLOriginMake(0, 0, 0)];
                                        finalTex = tex2;
                                    }
                                }
                                SweepItem it; it.tex = finalTex; it.fid = FmtId(fi); it.w = w; it.h = h; it.salt = salt;
                                it.writeBpr = upStride; it.blitBprZero = (h == 1);
                                it.blitBpr = (h == 1) ? 0u : ((i % 2 == 0) ? (w * bpp + bpp) : (w * bpp));
                                it.note = (h == 1) ? "bpr0" : ((i % 2 == 0) ? "tight" : "unaligned");
                                batch.push_back(it);
                            }
                            [bl endEncoding];
                            [cb commit];
                            [cb waitUntilCompleted];
                            runner.verifyBatch(ps, batch);
                        }
                    }
                }
            }
        });

        // 6. Texture views: pixel-format reinterpretation + cross-block-size buffer aliasing
        runPath("tex_views", [&](PathStats& ps) {
            struct ViewCase { FmtId srcFmt; FmtId viewFmt; const char* tag; };
            const ViewCase floatViews[] = {
                {FMT_R8,    FMT_A8,    "R8_to_A8"},
                {FMT_A8,    FMT_R8,    "A8_to_R8"},
                {FMT_RGBA8, FMT_BGRA8, "RGBA8_to_BGRA8"},
                {FMT_BGRA8, FMT_RGBA8, "BGRA8_to_RGBA8"},
                {FMT_BGRA8, FMT_RG16F, "BGRA8_to_RG16F"},
            };
            for (const auto& vc : floatViews) {
                uint32_t bpp = kFormats[vc.srcFmt].bpp;
                for (int bk = 0; bk < 3; ++bk) {
                    for (size_t off = 0; off < widths.size(); off += 60) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            std::vector<IOSurfaceRef> surfs;
                            for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                uint32_t w = widths[i], h = 17;
                                uint32_t salt = 800u + uint32_t(vc.viewFmt) * 10u + uint32_t(bk);
                                id<MTLTexture> baseTex = nil;
                                uint32_t actualBpr = w * bpp;
                                if (bk == 0) {
                                    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[vc.srcFmt].mtl
                                                                                                                  width:w height:h mipmapped:NO];
                                    td.storageMode = MTLStorageModeShared;
                                    td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
                                    baseTex = [gpu.dev newTextureWithDescriptor:td];
                                    if (baseTex) {
                                        std::vector<uint8_t> raw(size_t(w) * bpp * h);
                                        fill_pattern(vc.viewFmt, raw.data(), w, h, w * bpp, salt);
                                        [baseTex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:raw.data() bytesPerRow:w * bpp];
                                    }
                                } else {
                                    IOSurfaceRef s = make_iosurface(w, h, bpp, align_up(w * bpp, bk == 1 ? 16u : 64u), false);
                                    if (s) {
                                        actualBpr = uint32_t(IOSurfaceGetBytesPerRow(s));
                                        IOSurfaceLock(s, 0, nullptr);
                                        fill_pattern(vc.viewFmt, (uint8_t*)IOSurfaceGetBaseAddress(s), w, h, actualBpr, salt);
                                        IOSurfaceUnlock(s, 0, nullptr);
                                        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[vc.srcFmt].mtl
                                                                                                                      width:w height:h mipmapped:NO];
                                        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
                                        baseTex = [gpu.dev newTextureWithDescriptor:td iosurface:s plane:0];
                                        if (baseTex) surfs.push_back(s); else CFRelease(s);
                                    }
                                }
                                if (!baseTex) { runner.recordSkip(ps); continue; }
                                id<MTLTexture> viewTex = [baseTex newTextureViewWithPixelFormat:kFormats[vc.viewFmt].mtl];
                                if (!viewTex) { runner.recordSkip(ps); continue; }
                                SweepItem it; it.tex = viewTex; it.fid = vc.viewFmt; it.w = w; it.h = h;
                                it.salt = salt; it.writeBpr = actualBpr;
                                it.note = std::string(vc.tag) + (bk == 0 ? "_tex" : bk == 1 ? "_ios16" : "_ios64");
                                batch.push_back(it);
                            }
                            runner.verifyBatch(ps, batch);
                            for (IOSurfaceRef s : surfs) CFRelease(s);
                        }
                    }
                }
            }
            uint32_t alignAll = std::max<uint32_t>({uint32_t(gpu.minLinAlign[FMT_R8]),
                                                    uint32_t(gpu.minLinAlign[FMT_RGBA8]),
                                                    uint32_t(gpu.minLinAlign[FMT_RGBA16F])});
            for (size_t off = 0; off < widths.size(); off += 60) {
                @autoreleasepool {
                    std::vector<SweepItem> batch;
                    for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                        uint32_t w4 = widths[i], h = 17;
                        uint32_t bpr = align_up(w4 * 4u, alignAll);
                        id<MTLBuffer> buf = [gpu.dev newBufferWithLength:size_t(bpr) * h options:MTLResourceStorageModeShared];
                        if (!buf) continue;
                        fill_pattern(FMT_RGBA8, (uint8_t*)buf.contents, w4, h, bpr, 890u);
                        MTLTextureDescriptor* d4 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w4 height:h mipmapped:NO];
                        d4.storageMode = MTLStorageModeShared; d4.usage = MTLTextureUsageShaderRead;
                        id<MTLTexture> t4 = [buf newTextureWithDescriptor:d4 offset:0 bytesPerRow:bpr];
                        if (t4) {
                            SweepItem it; it.tex = t4; it.fid = FMT_RGBA8; it.w = w4; it.h = h;
                            it.salt = 890u; it.writeBpr = bpr; it.note = "buf_alias_4B";
                            batch.push_back(it);
                        }
                        uint32_t w1 = std::min(w4 * 4u, 760u);
                        MTLTextureDescriptor* d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:w1 height:h mipmapped:NO];
                        d1.storageMode = MTLStorageModeShared; d1.usage = MTLTextureUsageShaderRead;
                        id<MTLTexture> t1 = [buf newTextureWithDescriptor:d1 offset:0 bytesPerRow:bpr];
                        if (t1) {
                            std::vector<uint8_t> gb(size_t(w1) * h);
                            [t1 getBytes:gb.data() bytesPerRow:w1 fromRegion:MTLRegionMake2D(0, 0, w1, h) mipmapLevel:0];
                            bool match = true;
                            for (uint32_t y = 0; y < h && match; ++y)
                                if (memcmp(gb.data() + size_t(y) * w1, (uint8_t*)buf.contents + size_t(y) * bpr, w1) != 0)
                                    match = false;
                            if (match) runner.recordPass(ps);
                            else {
                                FailureRec f{}; f.path = ps.name; f.fmt = "R8_alias_RGBA8"; f.w = w1; f.h = h; f.bpr = bpr;
                                f.readMode = "getBytes"; f.note = "buffer_cross_bpp_mismatch";
                                runner.recordFail(ps, f);
                            }
                        }
                    }
                    runner.verifyBatch(ps, batch);
                }
            }
        });

        // 7. Mip levels (linear & opt/UBWC + mip views + generateMipmapsForTexture:)
        runPath("mip_levels", [&](PathStats& ps) {
            for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                uint32_t bpp = kFormats[fi].bpp;
                for (int opt = 0; opt < 2; ++opt) {
                    for (size_t off = 0; off < widths.size(); off += 20) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            for (size_t i = off; i < std::min(widths.size(), off + 20); ++i) {
                                uint32_t w0 = widths[i], h0 = 33;
                                uint32_t mips = 1, maxDim = std::max(w0, h0);
                                while ((maxDim >> mips) > 0 && mips < 6) ++mips;
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w0 height:h0 mipmapped:YES];
                                td.mipmapLevelCount = mips; td.storageMode = MTLStorageModeShared;
                                td.allowGPUOptimizedContents = opt ? YES : NO; td.usage = MTLTextureUsageShaderRead;
                                id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td];
                                if (!tex) { runner.recordSkip(ps); continue; }
                                for (uint32_t m = 0; m < mips; ++m) {
                                    uint32_t mw = std::max(1u, w0 >> m), mh = std::max(1u, h0 >> m);
                                    uint32_t salt = 900u + fi * 10u + m;
                                    std::vector<uint8_t> src(size_t(mw) * bpp * mh);
                                    fill_pattern(FmtId(fi), src.data(), mw, mh, mw * bpp, salt);
                                    [tex replaceRegion:MTLRegionMake2D(0, 0, mw, mh) mipmapLevel:m withBytes:src.data() bytesPerRow:mw * bpp];
                                }
                                std::vector<uint32_t> checkMips = {0u};
                                if (mips > 1) checkMips.push_back(1u);
                                if (mips > 2) checkMips.push_back(mips - 1u);
                                for (uint32_t m : checkMips) {
                                    uint32_t mw = std::max(1u, w0 >> m), mh = std::max(1u, h0 >> m);
                                    SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = mw; it.h = mh; it.mip = m;
                                    it.salt = 900u + fi * 10u + m;
                                    it.note = (opt ? "opt_m" : "lin_m") + std::to_string(m);
                                    batch.push_back(it);
                                    if (m > 0 && i % 5 == 0) {
                                        id<MTLTexture> mv = [tex newTextureViewWithPixelFormat:kFormats[fi].mtl
                                                                                   textureType:MTLTextureType2D
                                                                                        levels:NSMakeRange(m, 1)
                                                                                        slices:NSMakeRange(0, 1)];
                                        if (mv) {
                                            SweepItem iv = it; iv.tex = mv; iv.mip = 0;
                                            iv.note = (opt ? "opt_view_m" : "lin_view_m") + std::to_string(m);
                                            batch.push_back(iv);
                                        }
                                    }
                                }
                            }
                            runner.verifyBatch(ps, batch);
                        }
                    }
                }
            }
            for (uint32_t fi = 1; fi < FMT_COUNT; ++fi) {
                uint32_t bpp = kFormats[fi].bpp;
                for (int opt = 0; opt < 2; ++opt) {
                    for (size_t off = 0; off < widths.size(); off += 60) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                            for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                uint32_t w0 = widths[i];
                                if (w0 < 2 || (w0 & 1u)) continue;
                                uint32_t h0 = 16;
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w0 height:h0 mipmapped:YES];
                                td.storageMode = MTLStorageModeShared; td.allowGPUOptimizedContents = opt ? YES : NO;
                                td.usage = MTLTextureUsageShaderRead;
                                id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td];
                                if (!tex || tex.mipmapLevelCount < 2) continue;
                                uint32_t salt = 960u + fi;
                                std::vector<uint8_t> src(size_t(w0) * bpp * h0);
                                for (uint32_t y = 0; y < h0; ++y)
                                    for (uint32_t x = 0; x < w0; ++x)
                                        write_texel_bytes(FmtId(fi), src.data() + (size_t(y) * w0 + x) * bpp, x >> 1, y >> 1, salt);
                                [tex replaceRegion:MTLRegionMake2D(0, 0, w0, h0) mipmapLevel:0 withBytes:src.data() bytesPerRow:w0 * bpp];
                                [bl generateMipmapsForTexture:tex];
                                SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w0 >> 1; it.h = h0 >> 1; it.mip = 1;
                                it.salt = salt; it.note = opt ? "genmip_opt_m1" : "genmip_lin_m1";
                                batch.push_back(it);
                            }
                            [bl endEncoding];
                            [cb commit];
                            [cb waitUntilCompleted];
                            if (cb.status == MTLCommandBufferStatusCompleted) runner.verifyBatch(ps, batch);
                            else if (!batch.empty()) {
                                FailureRec f{}; f.path = ps.name; f.fmt = kFormats[fi].name; f.w = batch[0].w * 2; f.h = 16;
                                f.readMode = "generateMipmaps";
                                f.note = cb.error ? cb.error.localizedDescription.UTF8String : "cb_failed";
                                runner.recordFail(ps, f);
                            }
                        }
                    }
                }
            }
        });

        // 8. Heaps (MTLHeapTypeAutomatic & MTLHeapTypePlacement)
        runPath("heaps", [&](PathStats& ps) {
            MTLHeapDescriptor* hdAuto = [MTLHeapDescriptor new];
            hdAuto.type = MTLHeapTypeAutomatic; hdAuto.storageMode = MTLStorageModeShared; hdAuto.size = 32u * 1024u * 1024u;
            id<MTLHeap> heapAuto = [gpu.dev newHeapWithDescriptor:hdAuto];
            MTLHeapDescriptor* hdPlace = [MTLHeapDescriptor new];
            hdPlace.type = MTLHeapTypePlacement; hdPlace.storageMode = MTLStorageModeShared; hdPlace.size = 32u * 1024u * 1024u;
            id<MTLHeap> heapPlace = [gpu.dev newHeapWithDescriptor:hdPlace];

            for (int htype = 0; htype < 2; ++htype) {
                id<MTLHeap> heap = (htype == 0) ? heapAuto : heapPlace;
                if (!heap) continue;
                for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                    uint32_t bpp = kFormats[fi].bpp;
                    for (size_t off = 0; off < widths.size(); off += 60) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            NSUInteger placeCursor = 0;
                            for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                uint32_t w = widths[i], h = 17;
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w height:h mipmapped:NO];
                                td.storageMode = MTLStorageModeShared;
                                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                                id<MTLTexture> tex = nil;
                                if (htype == 0) tex = [heap newTextureWithDescriptor:td];
                                else {
                                    MTLSizeAndAlign sa = [gpu.dev heapTextureSizeAndAlignWithDescriptor:td];
                                    if (!sa.size || !sa.align) { runner.recordSkip(ps); continue; }
                                    placeCursor = (placeCursor + sa.align - 1) & ~(sa.align - 1);
                                    if (placeCursor + sa.size > heap.size) break;
                                    tex = [heap newTextureWithDescriptor:td offset:placeCursor];
                                    placeCursor += sa.size;
                                }
                                if (!tex) { runner.recordSkip(ps); continue; }
                                uint32_t salt = 1000u + uint32_t(htype) * 20u + fi;
                                std::vector<uint8_t> src(size_t(w) * bpp * h);
                                fill_pattern(FmtId(fi), src.data(), w, h, w * bpp, salt);
                                [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:src.data() bytesPerRow:w * bpp];
                                SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w; it.h = h; it.salt = salt;
                                it.note = (htype == 0) ? "auto" : "place";
                                batch.push_back(it);
                            }
                            runner.verifyBatch(ps, batch);
                            for (auto& it : batch) [it.tex makeAliasable];
                        }
                    }
                }
            }
        });

        // 9. Shared textures (MRT batched; skips cleanly if device returns nil)
        runPath("shared_tex", [&](PathStats& ps) {
            bool supported = [gpu.dev respondsToSelector:@selector(newSharedTextureWithDescriptor:)];
            if (!supported) { runner.recordSkip(ps); return; }
            for (uint32_t g = 0; g < 3 && supported; ++g) {
                const auto& grp = kMrtGroups[g];
                for (size_t off = 0; off < widths.size() && supported; off += 20) {
                    @autoreleasepool {
                        std::vector<MrtTarget> mrtBatch;
                        std::vector<SweepItem> readBatch;
                        for (size_t i = off; i < std::min(widths.size(), off + 20); ++i) {
                            uint32_t w = widths[i], h = 17;
                            MrtTarget mt; mt.group = g; mt.w = w; mt.h = h;
                            id<MTLTexture> imp[3]{};
                            bool ok = true;
                            for (uint32_t c = 0; c < grp.count; ++c) {
                                FmtId fi = grp.fmts[c];
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w height:h mipmapped:NO];
                                td.storageMode = MTLStorageModePrivate;
                                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                                mt.tex[c] = [gpu.dev newSharedTextureWithDescriptor:td];
                                MTLSharedTextureHandle* handle = mt.tex[c] ? [mt.tex[c] newSharedTextureHandle] : nil;
                                if (!handle) { supported = false; ok = false; runner.recordSkip(ps); break; }
                                imp[c] = [gpu.dev newSharedTextureWithHandle:handle];
                                mt.salts[c] = 1100u + uint32_t(fi);
                                if (!imp[c]) { ok = false; break; }
                            }
                            if (!ok) { if (!supported) break; continue; }
                            mrtBatch.push_back(mt);
                            for (uint32_t c = 0; c < grp.count; ++c) {
                                SweepItem it; it.tex = imp[c]; it.fid = grp.fmts[c]; it.w = w; it.h = h;
                                it.salt = mt.salts[c]; it.note = "shared";
                                readBatch.push_back(it);
                            }
                        }
                        if (!mrtBatch.empty() && gpu_render_mrt_batch(gpu, mrtBatch, RW_SYSMEM))
                            runner.verifyBatch(ps, readBatch);
                    }
                }
            }
        });

        // 10. Sampler descriptors + compute sample/read/write (including IOSurface shadow writeback!)
        runPath("sampler_and_compute", [&](PathStats& ps) {
            id<MTLBuffer> compOut = [gpu.dev newBufferWithLength:16u * 1024u * 1024u options:MTLResourceStorageModeShared];
            for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                uint32_t bpp = kFormats[fi].bpp;
                for (size_t off = 0; off < widths.size(); off += 60) {
                    @autoreleasepool {
                        std::vector<SweepItem> batch;
                        std::vector<IOSurfaceRef> surfs;
                        for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                            uint32_t w = widths[i], h = 17;
                            IOSurfaceRef s = make_iosurface(w, h, bpp, align_up(w * bpp, (i % 2 == 0) ? 16u : 64u), false);
                            if (!s) continue;
                            uint32_t bpr = uint32_t(IOSurfaceGetBytesPerRow(s));
                            uint32_t salt = 1200u + fi;
                            IOSurfaceLock(s, 0, nullptr);
                            fill_pattern(FmtId(fi), (uint8_t*)IOSurfaceGetBaseAddress(s), w, h, bpr, salt);
                            IOSurfaceUnlock(s, 0, nullptr);
                            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                          width:w height:h mipmapped:NO];
                            td.usage = MTLTextureUsageShaderRead;
                            id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td iosurface:s plane:0];
                            if (!tex) { CFRelease(s); continue; }
                            surfs.push_back(s);
                            SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w; it.h = h; it.salt = salt; it.writeBpr = bpr;
                            it.testBlit = false;
                            uint32_t sm = uint32_t(i % 4);
                            if (sm == 0) { it.unnormSampler = true; it.note = "unnorm"; }
                            else if (sm == 1) { it.customSampler = gpu.sampLinearNorm; it.note = "linear"; }
                            else if (sm == 2) { it.customSampler = gpu.sampRepeatNorm; it.note = "repeat"; }
                            else { it.customSampler = gpu.sampClampZeroNorm; it.note = "clamp0"; }
                            batch.push_back(it);
                        }
                        runner.verifyBatch(ps, batch);

                        // Batch all selected compute sample/read dispatches into 1 CB per useRead mode!
                        std::vector<size_t> sel;
                        for (size_t k = 0; k < batch.size(); ++k) {
                            uint32_t w = batch[k].w;
                            if ((w % 16 == 3) || w == 1 || w == 16 || w == 17 || w == 683) sel.push_back(k);
                        }
                        if (!sel.empty()) {
                            for (uint32_t useRead = 0; useRead < 2; ++useRead) {
                                id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                                [ce setComputePipelineState:gpu.compSamplePipe];
                                [ce setSamplerState:gpu.sampNearestNorm atIndex:0];
                                [ce setBuffer:compOut offset:0 atIndex:0];
                                std::vector<uint32_t> outBases;
                                uint32_t curBase = 0;
                                for (size_t k : sel) {
                                    const auto& it = batch[k];
                                    outBases.push_back(curBase);
                                    [ce setTexture:it.tex atIndex:0];
                                    CompUniforms cu{it.w, it.h, curBase, kFormats[it.fid].isFloat ? 1u : 0u, useRead, 0u};
                                    [ce setBytes:&cu length:sizeof(cu) atIndex:1];
                                    [ce dispatchThreadgroups:MTLSizeMake((it.w + 7) / 8, (it.h + 7) / 8, 1)
                                       threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                    curBase += it.w * it.h;
                                }
                                [ce endEncoding];
                                [cb commit];
                                [cb waitUntilCompleted];
                                if (cb.status != MTLCommandBufferStatusCompleted) {
                                    const auto& it = batch[sel[0]];
                                    FailureRec f{}; f.path = ps.name; f.fmt = kFormats[it.fid].name; f.w = it.w; f.h = it.h;
                                    f.bpr = it.writeBpr; f.readMode = useRead ? "comp_read" : "comp_sample";
                                    f.note = cb.error ? cb.error.localizedDescription.UTF8String : "cb_failed";
                                    runner.recordFail(ps, f);
                                    continue;
                                }
                                const uint16_t* raw = (const uint16_t*)compOut.contents;
                                for (size_t s = 0; s < sel.size(); ++s) {
                                    const auto& it = batch[sel[s]];
                                    const uint16_t* base = raw + size_t(outBases[s]) * 4;
                                    std::vector<Pixel4> got(size_t(it.w) * it.h);
                                    for (size_t p = 0; p < got.size(); ++p)
                                        for (int c = 0; c < 4; ++c) got[p].c[c] = f16_to_float(base[p * 4 + c]);
                                    FailureRec fail;
                                    if (verify_pixels(it.fid, it.w, it.h, it.writeBpr, it.salt, got, ps.name,
                                                      useRead ? "comp_read" : "comp_sample", fail, ps.fail < 120))
                                        runner.recordPass(ps);
                                    else runner.recordFail(ps, fail);
                                }
                            }
                        }
                        for (IOSurfaceRef s : surfs) CFRelease(s);
                    }
                }
            }
            for (uint32_t fi = 1; fi < FMT_COUNT; ++fi) {
                uint32_t bpp = kFormats[fi].bpp;
                for (int pm = 0; pm < 2; ++pm) {
                    for (size_t off = 0; off < widths.size(); off += 48) {
                        @autoreleasepool {
                            std::vector<SweepItem> batch;
                            std::vector<IOSurfaceRef> surfs;
                            id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                            [ce setComputePipelineState:gpu.compWritePipe];
                            for (size_t i = off; i < std::min(widths.size(), off + 48); ++i) {
                                uint32_t w = widths[i], h = 17;
                                IOSurfaceRef s = make_iosurface(w, h, bpp, align_up(w * bpp, pm == 0 ? 16u : 64u), false);
                                if (!s) continue;
                                uint32_t bpr = uint32_t(IOSurfaceGetBytesPerRow(s));
                                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                              width:w height:h mipmapped:NO];
                                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                                id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td iosurface:s plane:0];
                                if (!tex) { CFRelease(s); continue; }
                                surfs.push_back(s);
                                uint32_t salt = 1250u + uint32_t(pm) * 10u + fi;
                                [ce setTexture:tex atIndex:0];
                                GenUniforms gu{fi, salt};
                                [ce setBytes:&gu length:sizeof(gu) atIndex:0];
                                [ce dispatchThreadgroups:MTLSizeMake((w + 7) / 8, (h + 7) / 8, 1)
                                   threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                SweepItem it; it.tex = tex; it.fid = FmtId(fi); it.w = w; it.h = h;
                                it.salt = salt; it.writeBpr = bpr;
                                it.note = pm == 0 ? "cwrite_ios16" : "cwrite_ios64";
                                batch.push_back(it);
                            }
                            [ce endEncoding];
                            [cb commit];
                            [cb waitUntilCompleted];
                            if (cb.status == MTLCommandBufferStatusCompleted) {
                                runner.verifyBatch(ps, batch);
                                std::vector<Pixel4> got;
                                for (size_t k = 0; k < batch.size(); ++k) {
                                    const auto& it = batch[k];
                                    IOSurfaceLock(surfs[k], kIOSurfaceLockReadOnly, nullptr);
                                    const uint8_t* base = (const uint8_t*)IOSurfaceGetBaseAddress(surfs[k]);
                                    uint32_t bpr = uint32_t(IOSurfaceGetBytesPerRow(surfs[k]));
                                    got.resize(size_t(it.w) * it.h);
                                    for (uint32_t y = 0; y < it.h; ++y)
                                        for (uint32_t x = 0; x < it.w; ++x)
                                            got[size_t(y) * it.w + x] = decode_texel_bytes(it.fid, base + size_t(y) * bpr + size_t(x) * bpp);
                                    IOSurfaceUnlock(surfs[k], kIOSurfaceLockReadOnly, nullptr);
                                    FailureRec fail;
                                    if (verify_pixels(it.fid, it.w, it.h, bpr, it.salt, got, ps.name, it.note + "_cpu", fail, ps.fail < 120))
                                        runner.recordPass(ps);
                                    else runner.recordFail(ps, fail);
                                }
                            } else if (!batch.empty()) {
                                FailureRec f{}; f.path = ps.name; f.fmt = kFormats[fi].name; f.w = batch[0].w; f.h = 17;
                                f.readMode = pm == 0 ? "cwrite_ios16" : "cwrite_ios64";
                                f.note = cb.error ? cb.error.localizedDescription.UTF8String : "cb_failed";
                                runner.recordFail(ps, f);
                            }
                            for (IOSurfaceRef s : surfs) CFRelease(s);
                        }
                    }
                }
            }
        });

        // 10b. Render-stage argument buffer texture sampling (aligned min64 vs unaligned min16 IOSurface)
        runPath("argbuf_tex", [&](PathStats& ps) {
            if (!gpu.argSamplePipe || !gpu.argEncoder) { runner.recordSkip(ps); return; }
            const uint32_t encLen = uint32_t(align_up(uint32_t(gpu.argEncoder.encodedLength), 256u));
            std::vector<uint32_t> probeW = {1, 15, 16, 17, 31, 32, 33, 47, 48, 49, 63, 64, 65, 683, 704};
            for (int pm = 0; pm < 2; ++pm) {
                for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                    uint32_t bpp = kFormats[fi].bpp;
                    uint32_t mla = uint32_t(gpu.minLinAlign[fi]);
                    @autoreleasepool {
                        std::vector<IOSurfaceRef> surfs;
                        std::vector<id<MTLTexture>> texs;
                        std::vector<uint32_t> bprs, xOffs, yOffs, ws;
                        uint32_t curX = 0, curY = 0, h = 17;
                        id<MTLBuffer> argBuf = [gpu.dev newBufferWithLength:size_t(encLen) * probeW.size()
                                                                    options:MTLResourceStorageModeShared];
                        for (uint32_t w : probeW) {
                            uint32_t reqBpr = (pm == 0) ? align_up(w * bpp, mla) : align_up(w * bpp, 16u);
                            IOSurfaceRef s = make_iosurface(w, h, bpp, reqBpr, false);
                            if (!s) continue;
                            uint32_t abpr = uint32_t(IOSurfaceGetBytesPerRow(s));
                            IOSurfaceLock(s, 0, nullptr);
                            fill_pattern(FmtId(fi), (uint8_t*)IOSurfaceGetBaseAddress(s), w, h, abpr, 1290u + pm * 10u + fi);
                            IOSurfaceUnlock(s, 0, nullptr);
                            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                          width:w height:h mipmapped:NO];
                            td.usage = MTLTextureUsageShaderRead;
                            id<MTLTexture> tex = [gpu.dev newTextureWithDescriptor:td iosurface:s plane:0];
                            if (!tex) { CFRelease(s); continue; }
                            if (curX + w > runner.rtW) { curX = 0; curY += h; }
                            surfs.push_back(s); texs.push_back(tex); bprs.push_back(abpr);
                            xOffs.push_back(curX); yOffs.push_back(curY); ws.push_back(w);
                            curX += w;
                        }
                        if (texs.empty()) continue;
                        uint32_t usedY = curY + h;
                        id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                        rpd.colorAttachments[0].texture = runner.sampleRT;
                        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                        [enc setRenderPipelineState:gpu.argSamplePipe];
                        for (size_t k = 0; k < texs.size(); ++k) {
                            [gpu.argEncoder setArgumentBuffer:argBuf offset:k * encLen];
                            [gpu.argEncoder setTexture:texs[k] atIndex:0];
                            [gpu.argEncoder setSamplerState:gpu.sampNearestNorm atIndex:1];
                            [enc useResource:texs[k] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
                            QuadUniforms u{ws[k], h, xOffs[k], yOffs[k], runner.rtW, runner.rtH,
                                           kFormats[fi].isFloat ? 1u : 0u, 1u, 0u, 0u};
                            [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
                            [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
                            [enc setFragmentBuffer:argBuf offset:k * encLen atIndex:1];
                            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                        }
                        [enc endEncoding];
                        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                        [bl copyFromTexture:runner.sampleRT sourceSlice:0 sourceLevel:0
                               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(runner.rtW, usedY, 1)
                                   toBuffer:runner.sampleRTBuf destinationOffset:0
                         destinationBytesPerRow:runner.rtW * 8 destinationBytesPerImage:0];
                        [bl endEncoding];
                        [cb commit];
                        [cb waitUntilCompleted];
                        if (cb.status != MTLCommandBufferStatusCompleted) {
                            FailureRec f{}; f.path = ps.name; f.fmt = kFormats[fi].name;
                            f.w = ws[0]; f.h = h; f.bpr = bprs[0];
                            f.readMode = pm == 0 ? "argbuf_mla" : "argbuf_min16";
                            f.note = cb.error ? cb.error.localizedDescription.UTF8String : "cb_failed";
                            runner.recordFail(ps, f);
                        } else {
                            const uint16_t* rtRaw = (const uint16_t*)runner.sampleRTBuf.contents;
                            std::vector<Pixel4> got;
                            for (size_t k = 0; k < texs.size(); ++k) {
                                got.resize(size_t(ws[k]) * h);
                                for (uint32_t y = 0; y < h; ++y) {
                                    const uint16_t* row = rtRaw + (size_t(yOffs[k] + y) * runner.rtW + xOffs[k]) * 4;
                                    for (uint32_t x = 0; x < ws[k]; ++x)
                                        for (int c = 0; c < 4; ++c) got[size_t(y) * ws[k] + x].c[c] = f16_to_float(row[x * 4 + c]);
                                }
                                FailureRec fail;
                                if (verify_pixels(FmtId(fi), ws[k], h, bprs[k], 1290u + pm * 10u + fi, got, ps.name,
                                                  pm == 0 ? "argbuf_mla" : "argbuf_min16", fail, ps.fail < 120))
                                    runner.recordPass(ps);
                                else runner.recordFail(ps, fail);
                            }
                        }
                        for (IOSurfaceRef s : surfs) CFRelease(s);
                    }
                }
            }
        });

        // 11. Cross-process IOSurface (child writes by CPU & MRT GPU; parent samples + blits)
        ChildPipe child;
        if (child.start(argv[0])) {
            auto runXprocCpu = [&](const char* name, int pitchMode) {
                runPath(name, [&](PathStats& ps) {
                    uint32_t h = 17;
                    for (uint32_t fi = 0; fi < FMT_COUNT; ++fi) {
                        uint32_t bpp = kFormats[fi].bpp;
                        uint32_t mla = uint32_t(gpu.minLinAlign[fi]);
                        for (size_t off = 0; off < widths.size(); off += 60) {
                            @autoreleasepool {
                                std::vector<SweepItem> batch;
                                std::vector<IOSurfaceRef> surfs;
                                std::vector<uint32_t> sids;
                                for (size_t i = off; i < std::min(widths.size(), off + 60); ++i) {
                                    uint32_t w = widths[i];
                                    uint32_t reqBpr = (pitchMode == 0) ? align_up(w * bpp, 16u)
                                                    : (pitchMode == 1) ? align_up(w * bpp, mla)
                                                                       : (align_up(w * bpp, mla) + 64u);
                                    IOSurfaceRef s = make_iosurface(w, h, bpp, reqBpr, true);
                                    if (!s) { runner.recordSkip(ps); continue; }
                                    surfs.push_back(s);
                                    sids.push_back(IOSurfaceGetID(s));
                                    SweepItem it; it.fid = FmtId(fi); it.w = w; it.h = h;
                                    it.salt = 1300u + uint32_t(pitchMode) * 10u + fi;
                                    it.writeBpr = uint32_t(IOSurfaceGetBytesPerRow(s));
                                    batch.push_back(it);
                                }
                                if (batch.empty()) continue;
                                fprintf(child.toChild, "WRITE CPU %zu\n", batch.size());
                                for (size_t k = 0; k < batch.size(); ++k)
                                    fprintf(child.toChild, "%u %u %u %u %u\n",
                                            sids[k], uint32_t(batch[k].fid), batch[k].w, batch[k].h, batch[k].salt);
                                fflush(child.toChild);
                                char reply[64] = {};
                                if (!fgets(reply, sizeof(reply), child.fromChild) || strncmp(reply, "OK", 2) != 0) {
                                    FailureRec f{}; f.path = ps.name; f.fmt = kFormats[fi].name; f.w = batch[0].w; f.h = h;
                                    f.readMode = "xproc_child"; f.note = reply[0] ? reply : "child_eof";
                                    runner.recordFail(ps, f);
                                    for (IOSurfaceRef s : surfs) CFRelease(s);
                                    continue;
                                }
                                for (size_t k = 0; k < batch.size(); ++k) {
                                    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[fi].mtl
                                                                                                                  width:batch[k].w height:h mipmapped:NO];
                                    td.usage = MTLTextureUsageShaderRead;
                                    batch[k].tex = [gpu.dev newTextureWithDescriptor:td iosurface:surfs[k] plane:0];
                                }
                                runner.verifyBatch(ps, batch);
                                for (IOSurfaceRef s : surfs) CFRelease(s);
                            }
                        }
                    }
                });
            };
            auto runXprocGpu = [&](const char* name, int pitchMode) {
                runPath(name, [&](PathStats& ps) {
                    uint32_t h = 17;
                    for (uint32_t g = 0; g < 3; ++g) {
                        const auto& grp = kMrtGroups[g];
                        for (size_t off = 0; off < widths.size(); off += 20) {
                            @autoreleasepool {
                                struct XItem { uint32_t w; uint32_t sids[3]; uint32_t salts[3]; };
                                std::vector<XItem> xitems;
                                std::vector<SweepItem> batch;
                                std::vector<IOSurfaceRef> surfs;
                                for (size_t i = off; i < std::min(widths.size(), off + 20); ++i) {
                                    uint32_t w = widths[i];
                                    XItem xi{}; xi.w = w;
                                    IOSurfaceRef localS[3]{};
                                    bool ok = true;
                                    for (uint32_t c = 0; c < grp.count; ++c) {
                                        FmtId fi = grp.fmts[c];
                                        uint32_t bpp = kFormats[fi].bpp;
                                        uint32_t mla = uint32_t(gpu.minLinAlign[fi]);
                                        uint32_t reqBpr = (pitchMode == 0) ? align_up(w * bpp, 16u)
                                                        : (pitchMode == 1) ? align_up(w * bpp, mla)
                                                                           : (align_up(w * bpp, mla) + 64u);
                                        localS[c] = make_iosurface(w, h, bpp, reqBpr, true);
                                        if (!localS[c]) { ok = false; break; }
                                        xi.sids[c] = IOSurfaceGetID(localS[c]);
                                        xi.salts[c] = 1350u + uint32_t(pitchMode) * 10u + uint32_t(fi);
                                    }
                                    if (!ok) {
                                        for (uint32_t c = 0; c < grp.count; ++c) if (localS[c]) CFRelease(localS[c]);
                                        runner.recordSkip(ps); continue;
                                    }
                                    xitems.push_back(xi);
                                    for (uint32_t c = 0; c < grp.count; ++c) {
                                        surfs.push_back(localS[c]);
                                        SweepItem it; it.fid = grp.fmts[c]; it.w = w; it.h = h;
                                        it.salt = xi.salts[c]; it.writeBpr = uint32_t(IOSurfaceGetBytesPerRow(localS[c]));
                                        batch.push_back(it);
                                    }
                                }
                                if (xitems.empty()) continue;
                                fprintf(child.toChild, "WRITE GPU %zu\n", xitems.size());
                                for (const auto& xi : xitems)
                                    fprintf(child.toChild, "%u %u %u %u %u %u %u %u %u\n",
                                            g, xi.w, h, xi.sids[0], xi.salts[0], xi.sids[1], xi.salts[1],
                                            xi.sids[2], xi.salts[2]);
                                fflush(child.toChild);
                                char reply[64] = {};
                                if (!fgets(reply, sizeof(reply), child.fromChild) || strncmp(reply, "OK", 2) != 0) {
                                    FailureRec f{}; f.path = ps.name; f.fmt = kFormats[grp.fmts[0]].name;
                                    f.w = xitems[0].w; f.h = h;
                                    f.readMode = "xproc_child_gpu"; f.note = reply[0] ? reply : "child_eof";
                                    runner.recordFail(ps, f);
                                    for (IOSurfaceRef s : surfs) CFRelease(s);
                                    continue;
                                }
                                for (size_t k = 0; k < batch.size(); ++k) {
                                    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormats[batch[k].fid].mtl
                                                                                                                  width:batch[k].w height:h mipmapped:NO];
                                    td.usage = MTLTextureUsageShaderRead;
                                    batch[k].tex = [gpu.dev newTextureWithDescriptor:td iosurface:surfs[k] plane:0];
                                }
                                runner.verifyBatch(ps, batch);
                                for (IOSurfaceRef s : surfs) CFRelease(s);
                            }
                        }
                    }
                });
            };
            runXprocCpu("xproc_ios_cpu_min16", 0);
            runXprocCpu("xproc_ios_cpu_min",   1);
            runXprocCpu("xproc_ios_cpu_above", 2);
            runXprocGpu("xproc_ios_gpu_min16", 0);
            runXprocGpu("xproc_ios_gpu_min",   1);
            runXprocGpu("xproc_ios_gpu_above", 2);
            child.stop();
        } else {
            fprintf(stderr, "Failed to spawn cross-process child worker\n");
            return 2;
        }

        const double totalSec = now_sec() - tStart;

        {
            std::string fp = outDir + "/failures.tsv";
            FILE* ff = fopen(fp.c_str(), "w");
            if (ff) {
                fprintf(ff, "path\tformat\tw\th\tbpr\tread_mode\tbad_x\tbad_y\texpected\tactual\tsrc_x\tsrc_y\tshear_bpr\tshear_match_pct\tnote\n");
                for (const auto& f : runner.allFailures) {
                    fprintf(ff, "%s\t%s\t%u\t%u\t%u\t%s\t%u\t%u\t(%.0f,%.0f,%.0f,%.0f)\t(%.0f,%.0f,%.0f,%.0f)\t%d\t%d\t%s\t%.1f\t%s\n",
                            f.path.c_str(), f.fmt.c_str(), f.w, f.h, f.bpr, f.readMode.c_str(),
                            f.badX, f.badY,
                            f.expected.c[0], f.expected.c[1], f.expected.c[2], f.expected.c[3],
                            f.actual.c[0], f.actual.c[1], f.actual.c[2], f.actual.c[3],
                            f.srcX, f.srcY,
                            f.shearFound ? std::to_string(f.shearBpr).c_str() : "none",
                            f.shearMatchPct, f.note.c_str());
                }
                fclose(ff);
            }
        }

        {
            std::string sp = outDir + "/summary.txt";
            FILE* sf = fopen(sp.c_str(), "w");
            if (sf) {
                fprintf(sf, "device: %s\n", gpu.dev.name.UTF8String);
                fprintf(sf, "elapsed_sec: %.2f\n", totalSec);
                fprintf(sf, "total_pass: %llu\ntotal_fail: %llu\ntotal_skip: %llu\n\n",
                        (unsigned long long)runner.totalPass,
                        (unsigned long long)runner.totalFail,
                        (unsigned long long)runner.totalSkip);
                fprintf(sf, "%-24s %8s %8s %8s %7s\n", "path", "pass", "fail", "skip", "sec");
                for (const auto& ps : runner.stats) {
                    fprintf(sf, "%-24s %8llu %8llu %8llu %7.2f\n",
                            ps.name.c_str(), (unsigned long long)ps.pass, (unsigned long long)ps.fail,
                            (unsigned long long)ps.skip, ps.sec);
                }
                if (!runner.allFailures.empty()) {
                    fprintf(sf, "\nFirst failures per (path, format, read_mode):\n");
                    for (const auto& ps : runner.stats) {
                        for (const auto& f : ps.firstPerFmt) {
                            fprintf(sf, "  %s [%s %ux%u bpr=%u %s] first_bad=(%u,%u) exp=(%.0f,%.0f,%.0f,%.0f) act=(%.0f,%.0f,%.0f,%.0f) src=(%d,%d) shear_bpr=%s (%.1f%%) %s\n",
                                    f.path.c_str(), f.fmt.c_str(), f.w, f.h, f.bpr, f.readMode.c_str(),
                                    f.badX, f.badY,
                                    f.expected.c[0], f.expected.c[1], f.expected.c[2], f.expected.c[3],
                                    f.actual.c[0], f.actual.c[1], f.actual.c[2], f.actual.c[3],
                                    f.srcX, f.srcY,
                                    f.shearFound ? std::to_string(f.shearBpr).c_str() : "none",
                                    f.shearMatchPct, f.note.c_str());
                        }
                    }
                }
                fclose(sf);
            }
        }

        printf("DONE device=%s pass=%llu fail=%llu skip=%llu elapsed=%.2fs\n",
               gpu.dev.name.UTF8String,
               (unsigned long long)runner.totalPass,
               (unsigned long long)runner.totalFail,
               (unsigned long long)runner.totalSkip,
               totalSec);
        return runner.totalFail == 0 ? 0 : 1;
    }
}
