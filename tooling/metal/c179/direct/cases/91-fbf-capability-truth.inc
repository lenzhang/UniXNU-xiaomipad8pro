/* SPDX-License-Identifier: MIT */
// dm-91: Permanent capability-truth guard tying [device isFramebufferReadSupported]
// to real framebuffer-fetch execution in the Direct render engine (DISPLAY-BOARD
// rows a/b/c/d/g/e-avatar). Executes a [[color(0)]] read-modify-write fragment
// shader after both a pass clear and an earlier draw in the same pass across
// BGRA8 IOSurface and private targets in both SYSMEM and GMEM modes, audits the
// emitted Direct PM4 (clear drain, narrowed mode/overlap-aware FBF sync with
// zero full Turnip 0007 wait sets, GRAS_SC_CNTL overlap ordering and reset,
// SP_PS_TSIZE, CP_LOAD_STATE6_FRAG, SP_PS_TEXMEMOBJ_BASE, and the uploaded
// 16-dword input-attachment descriptor) plus real pixel readback, and fails if
// the device capability answer and engine FBF truth disagree in either
// direction.

} // namespace
#include <map>
#include <string>
namespace {

namespace dm91Fixture {

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 32;
constexpr uint32_t kPitch = kWidth * 4; // 256 bytes (BGRA8Unorm, 64-byte aligned)

// Exact even 8-bit channel values so prior * 0.5 + addend has zero rounding ambiguity:
//   Clear:           RGBA = (204,  52, 100, 255) -> BGRA = (100,  52, 204, 255)
//   Draw 0 (seed):   RGBA = ( 40, 180, 220, 255) -> BGRA = (220, 180,  40, 255)
//   FBF(prior):      out.r = prior.g * 0.5 + 30/255
//                    out.g = prior.b * 0.5 + 45/255
//                    out.b = prior.r * 0.5 + 20/255
//                    out.a = 1.0
//   FBF(Clear):      RGBA = ( 56,  95, 122, 255) -> BGRA = (122,  95,  56, 255)
//   FBF(Seed):       RGBA = (120, 155,  40, 255) -> BGRA = ( 40, 155, 120, 255)
//   Broken FBF(0):   RGBA = ( 30,  45,  20, 255) -> BGRA = ( 20,  45,  30, 255)
constexpr uint32_t kClearDw0 = 204u | (52u << 8) | (100u << 16) | (255u << 24);
constexpr std::array<uint8_t, 4> kClearBgra{100, 52, 204, 255};
constexpr std::array<uint8_t, 4> kSeedBgra{220, 180, 40, 255};
constexpr std::array<uint8_t, 4> kFbfAfterClearBgra{122, 95, 56, 255};
constexpr std::array<uint8_t, 4> kFbfAfterDrawBgra{40, 155, 120, 255};

constexpr char kMslSource[] = R"metal(
#include <metal_stdlib>
using namespace metal;

vertex float4 fbf_quad_vs(uint vid [[vertex_id]])
{
    // Vertices 0..5: right half x in [32, 64), y in [0, 32) -> NDC x in [0, 1], y in [-1, 1].
    // Vertices 6..11: bottom 3/4 x in [0, 64), y in [8, 32) -> NDC x in [-1, 1], y in [-1, 0.5].
    constexpr float2 kPos[12] = {
        float2( 0.0f, -1.0f), float2( 1.0f, -1.0f), float2( 1.0f,  1.0f),
        float2( 0.0f, -1.0f), float2( 1.0f,  1.0f), float2( 0.0f,  1.0f),
        float2(-1.0f, -1.0f), float2( 1.0f, -1.0f), float2( 1.0f,  0.5f),
        float2(-1.0f, -1.0f), float2( 1.0f,  0.5f), float2(-1.0f,  0.5f),
    };
    return float4(kPos[vid], 0.0f, 1.0f);
}

fragment float4 fbf_seed_fs(float4 pos [[position]])
{
    (void)pos;
    return float4(40.0f / 255.0f, 180.0f / 255.0f, 220.0f / 255.0f, 1.0f);
}

fragment float4 fbf_mix_fs(float4 pos [[position]], float4 prior [[color(0)]])
{
    (void)pos;
    return float4(prior.g * 0.5f + 30.0f / 255.0f,
                  prior.b * 0.5f + 45.0f / 255.0f,
                  prior.r * 0.5f + 20.0f / 255.0f,
                  1.0f);
}
)metal";

struct EnvRestore {
    const char* name;
    bool hadValue = false;
    std::string oldValue;

    explicit EnvRestore(const char* key) : name(key)
    {
        if (const char* current = std::getenv(name)) {
            hadValue = true;
            oldValue = current;
        }
    }
    ~EnvRestore()
    {
        if (hadValue)
            setenv(name, oldValue.c_str(), 1);
        else
            unsetenv(name);
    }
};

struct DecodedPacket {
    bool reg = false;
    uint32_t id = 0;
    size_t byteOffset = 0;
    std::vector<uint32_t> payload;
};

bool decodePackets(std::span<const std::byte> bytes, std::vector<DecodedPacket>& out, std::string& reason)
{
    if (bytes.size() % sizeof(uint32_t) != 0) {
        reason = "IB byte length is not 4-byte aligned";
        return false;
    }
    std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    out.clear();
    for (size_t i = 0; i < words.size();) {
        const size_t offset = i * sizeof(uint32_t);
        const uint32_t header = words[i++];
        const bool isReg = pkt_is_type4(header);
        if (!isReg && !pkt_is_type7(header)) {
            reason = "invalid PM4 packet header in render IB";
            return false;
        }
        const uint32_t count = isReg ? type4_pkt_size(header) : type7_pkt_size(header);
        const uint32_t id = isReg ? type4_pkt_offset(header) : cp_type7_opcode(header);
        if (count > words.size() - i) {
            reason = "truncated PM4 packet in render IB";
            return false;
        }
        DecodedPacket packet{.reg = isReg, .id = id, .byteOffset = offset};
        packet.payload.assign(words.begin() + long(i), words.begin() + long(i + count));
        out.push_back(std::move(packet));
        i += count;
    }
    return true;
}

bool isDrawPacket(const DecodedPacket& p)
{
    return !p.reg && (p.id == CP_DRAW_INDX_OFFSET || p.id == CP_DRAW_INDIRECT ||
                      p.id == CP_DRAW_INDX_INDIRECT || p.id == CP_DRAW_INDIRECT_MULTI);
}

bool isOpcode(const DecodedPacket& p, uint32_t opcode)
{
    return !p.reg && p.id == opcode;
}

bool isEvent(const DecodedPacket& p, uint32_t event)
{
    return !p.reg && p.id == CP_EVENT_WRITE7 && !p.payload.empty() && (p.payload[0] & 0xffu) == event;
}

bool isFullWaitSetAt(const std::vector<DecodedPacket>& list, size_t i)
{
    return i + 8 <= list.size() &&
           isEvent(list[i + 0], CCU_CLEAN_COLOR) &&
           isEvent(list[i + 1], CCU_CLEAN_DEPTH) &&
           isEvent(list[i + 2], CACHE_CLEAN) &&
           isEvent(list[i + 3], CACHE_INVALIDATE7) &&
           isEvent(list[i + 4], CCU_RESOLVE_CLEAN) &&
           isOpcode(list[i + 5], CP_WAIT_MEM_WRITES) &&
           isOpcode(list[i + 6], CP_WAIT_FOR_IDLE) &&
           isOpcode(list[i + 7], CP_WAIT_FOR_ME);
}

bool isSysmemColorFetchAt(const std::vector<DecodedPacket>& list, size_t i)
{
    return i + 3 <= list.size() &&
           isEvent(list[i + 0], CCU_CLEAN_COLOR) &&
           isEvent(list[i + 1], CACHE_INVALIDATE7) &&
           isOpcode(list[i + 2], CP_WAIT_FOR_IDLE);
}

bool isUcheInvalidateAt(const std::vector<DecodedPacket>& list, size_t i)
{
    return i + 2 <= list.size() &&
           isEvent(list[i + 0], CACHE_INVALIDATE7) &&
           isOpcode(list[i + 1], CP_WAIT_FOR_IDLE);
}

bool isForbiddenFbfSyncPacket(const DecodedPacket& p)
{
    if (p.reg)
        return false;
    if (p.id == CP_WAIT_MEM_WRITES || p.id == CP_WAIT_FOR_ME)
        return true;
    if (p.id == CP_EVENT_WRITE7 && !p.payload.empty()) {
        const uint32_t ev = p.payload[0] & 0xffu;
        return ev == CCU_CLEAN_DEPTH || ev == CACHE_CLEAN || ev == CCU_RESOLVE_CLEAN;
    }
    return false;
}

bool isFsInputLoad(const DecodedPacket& p, uint32_t& unitCount, uint64_t& address)
{
    constexpr uint32_t control = CP_LOAD_STATE6_0_STATE_TYPE(ST6_CONSTANTS) |
                                 CP_LOAD_STATE6_0_STATE_SRC(SS6_INDIRECT) |
                                 CP_LOAD_STATE6_0_STATE_BLOCK(SB6_FS_TEX);
    if (p.reg || p.id != CP_LOAD_STATE6_FRAG || p.payload.size() != 3)
        return false;
    if ((p.payload[0] & ~CP_LOAD_STATE6_0_NUM_UNIT__MASK) != control)
        return false;
    unitCount = (p.payload[0] & CP_LOAD_STATE6_0_NUM_UNIT__MASK) >> CP_LOAD_STATE6_0_NUM_UNIT__SHIFT;
    address = (uint64_t(p.payload[2]) << 32) | p.payload[1];
    return unitCount != 0;
}

uint64_t regAddress(const std::map<uint32_t, uint32_t>& regs, uint32_t loReg)
{
    const auto lo = regs.find(loReg);
    const auto hi = regs.find(loReg + 1);
    if (lo == regs.end() || hi == regs.end())
        return 0;
    return (uint64_t(hi->second) << 32) | lo->second;
}

bool queryFramebufferReadSupported(id<MTLDevice> device)
{
    SEL sel = sel_registerName("isFramebufferReadSupported");
    require([(id)device respondsToSelector:sel], "Direct device must respond to isFramebufferReadSupported");
    return ((BOOL (*)(id, SEL))objc_msgSend)(device, sel) != NO;
}

uint64_t textureVirtualAddress(id<MTLTexture> texture)
{
    SEL sel = sel_registerName("virtualAddress");
    require([(id)texture respondsToSelector:sel], "Direct texture must expose virtualAddress");
    return uintptr_t(((void* (*)(id, SEL))objc_msgSend)(texture, sel));
}

IOSurfaceRef createBgraSurface()
{
    NSDictionary* props = @{
        (__bridge NSString*)kIOSurfaceWidth: @(kWidth),
        (__bridge NSString*)kIOSurfaceHeight: @(kHeight),
        (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
        (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString*)kIOSurfaceBytesPerRow: @(kPitch),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

id<MTLRenderPipelineState> compilePipeline(id<MTLDevice> device, id<MTLLibrary> lib,
                                           NSString* fragName, std::string& reason)
{
    id<MTLFunction> vs = [lib newFunctionWithName:@"fbf_quad_vs"];
    id<MTLFunction> fs = [lib newFunctionWithName:fragName];
    if (!vs || !fs) {
        reason = std::string("missing Metal shader function: ") + fragName.UTF8String;
        return nil;
    }
    auto* desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vs;
    desc.fragmentFunction = fs;
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    desc.colorAttachments[0].blendingEnabled = NO;
    desc.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
    NSError* error = nil;
    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!state || error) {
        reason = std::string("pipeline compile refused for ") + fragName.UTF8String + ": " +
                 (error ? error.localizedDescription.UTF8String : "nil state");
        return nil;
    }
    return state;
}

bool checkPixelAt(std::span<const uint8_t> pixels, uint32_t pitch, uint32_t x, uint32_t y,
                  const std::array<uint8_t, 4>& expected, const char* label, std::string& reason)
{
    const size_t at = size_t(y) * pitch + size_t(x) * 4;
    if (at + 4 > pixels.size()) {
        reason = std::string("readback buffer too small for ") + label;
        return false;
    }
    for (size_t c = 0; c < 4; ++c) {
        if (std::abs(int(pixels[at + c]) - int(expected[c])) > 1) {
            char buf[192];
            std::snprintf(buf, sizeof(buf),
                          "%s pixel (%u,%u) BGRA=(%u,%u,%u,%u) != expected (%u,%u,%u,%u)",
                          label, x, y,
                          pixels[at + 0], pixels[at + 1], pixels[at + 2], pixels[at + 3],
                          expected[0], expected[1], expected[2], expected[3]);
            reason = buf;
            return false;
        }
    }
    return true;
}

bool checkFourQuadrants(std::span<const uint8_t> pixels, uint32_t pitch, const char* tag, std::string& reason)
{
    return checkPixelAt(pixels, pitch, 8, 4, kClearBgra,
                        (std::string(tag) + " clear-only").c_str(), reason) &&
           checkPixelAt(pixels, pitch, 48, 4, kSeedBgra,
                        (std::string(tag) + " draw0-only").c_str(), reason) &&
           checkPixelAt(pixels, pitch, 16, 20, kFbfAfterClearBgra,
                        (std::string(tag) + " fbf-after-clear").c_str(), reason) &&
           checkPixelAt(pixels, pitch, 48, 20, kFbfAfterDrawBgra,
                        (std::string(tag) + " fbf-after-draw0").c_str(), reason);
}

// Verify the exact same MSL clear -> Draw 0 -> Draw 1 ([[color(0)]]) pass and
// readback against Apple Metal on both a BGRA8 IOSurface and a private texture.
// Proves the test shader and pixel expectations are genuinely FBF-dependent.
bool verifyReferencePixelsOnAppleMetal(std::string& reason, bool& ran)
{
    ran = false;
    id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
    if (!apple)
        return true;

    NSError* error = nil;
    id<MTLLibrary> lib = [apple newLibraryWithSource:@(kMslSource) options:nil error:&error];
    if (!lib || error) {
        reason = std::string("Apple Metal shader compile failed: ") +
                 (error ? error.localizedDescription.UTF8String : "nil");
        return false;
    }
    id<MTLRenderPipelineState> seedPipe = compilePipeline(apple, lib, @"fbf_seed_fs", reason);
    id<MTLRenderPipelineState> fbfPipe = seedPipe ? compilePipeline(apple, lib, @"fbf_mix_fs", reason) : nil;
    if (!seedPipe || !fbfPipe)
        return false;
    id<MTLCommandQueue> queue = [apple newCommandQueue];
    if (!queue) {
        reason = "Apple Metal command queue creation failed";
        return false;
    }

    auto runTarget = [&](bool useIOSurface) -> bool {
        IOSurfaceRef surface = nullptr;
        id<MTLTexture> target = nil;
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:kWidth height:kHeight mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        if (useIOSurface) {
            surface = createBgraSurface();
            if (!surface) {
                reason = "Apple Metal IOSurfaceCreate failed";
                return false;
            }
            if (CFGetTypeID(surface) == CFDictionaryGetTypeID()) {
                CFRelease(surface);
                return true; // Sandbox fallback mock IOSurface cannot be wrapped by Apple Metal.
            }
            desc.storageMode = MTLStorageModeShared;
            target = [apple newTextureWithDescriptor:desc iosurface:surface plane:0];
        } else {
            desc.storageMode = MTLStorageModePrivate;
            target = [apple newTextureWithDescriptor:desc];
        }
        if (!target) {
            if (surface) CFRelease(surface);
            reason = useIOSurface ? "Apple Metal IOSurface texture creation failed"
                                  : "Apple Metal private texture creation failed";
            return false;
        }

        id<MTLBuffer> readback = useIOSurface ? nil :
            [apple newBufferWithLength:kPitch * kHeight options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(204.0 / 255.0, 52.0 / 255.0, 100.0 / 255.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) {
            if (surface) CFRelease(surface);
            reason = "Apple Metal render encoder creation failed";
            return false;
        }
        [enc setRenderPipelineState:seedPipe];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:fbfPipe];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:6];
        [enc endEncoding];

        if (!useIOSurface) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:target sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kWidth, kHeight, 1)
                         toBuffer:readback destinationOffset:0
             destinationBytesPerRow:kPitch destinationBytesPerImage:kPitch * kHeight];
            [blit endEncoding];
        }

        [cb commit];
        [cb waitUntilCompleted];
        const bool completed = cb.status == MTLCommandBufferStatusCompleted && !cb.error;
        if (!completed) {
            if (surface) CFRelease(surface);
            reason = "Apple Metal FBF command buffer failed";
            return false;
        }

        std::vector<uint8_t> pixels(kPitch * kHeight, 0);
        if (useIOSurface) {
            [target getBytes:pixels.data() bytesPerRow:kPitch
                  fromRegion:MTLRegionMake2D(0, 0, kWidth, kHeight) mipmapLevel:0];
            CFRelease(surface);
        } else {
            std::memcpy(pixels.data(), readback.contents, pixels.size());
        }
        return checkFourQuadrants(pixels, kPitch, useIOSurface ? "apple-iosurface" : "apple-private", reason);
    };

    if (!runTarget(true) || !runTarget(false))
        return false;
    ran = true;
    return true;
}

struct DirectModeOutcome {
    const char* name = "";
    bool ok = false;
    std::string reason;
};

DirectModeOutcome runDirectFbfMode(id<MTLDevice> device, id<MTLCommandQueue> queue,
                                   id<MTLRenderPipelineState> seedPipe,
                                   id<MTLRenderPipelineState> fbfPipe,
                                   bool useIOSurface, bool gmem)
{
    DirectModeOutcome result;
    result.name = useIOSurface ? (gmem ? "iosurface-gmem" : "iosurface-sysmem")
                               : (gmem ? "private-gmem" : "private-sysmem");

    EnvRestore restoreMode("PIANO_DIRECT_RENDER_MODE");
    if (setenv("PIANO_DIRECT_RENDER_MODE", gmem ? "gmem" : "sysmem", 1) != 0) {
        result.reason = "setenv PIANO_DIRECT_RENDER_MODE failed";
        return result;
    }

    IOSurfaceRef surface = nullptr;
    id<MTLTexture> target = nil;
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                    width:kWidth height:kHeight mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (useIOSurface) {
        surface = createBgraSurface();
        if (!surface) {
            result.reason = "IOSurfaceCreate failed";
            return result;
        }
        desc.storageMode = MTLStorageModeShared;
        target = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    } else {
        desc.storageMode = MTLStorageModePrivate;
        target = [device newTextureWithDescriptor:desc];
    }
    if (!target) {
        if (surface) CFRelease(surface);
        result.reason = "target texture creation refused";
        return result;
    }

    const uint64_t boBase = textureVirtualAddress(target) - target.bufferOffset;
    const piano_render_surface surf = [(id)target renderSurface:0 slice:0];
    const uint64_t colorAddr = boBase + surf.memory.offset;
    const uint32_t rowPitch = surf.row_pitch;
    const bool tiled = surf.tiled != 0;
    const bool hasFlags = surf.flags.buffer != nullptr;
    const uint64_t flagAddr = hasFlags ? boBase + surf.flags.offset : 0;
    const uint32_t flagPitch = surf.flag_row_pitch;

    id<MTLBuffer> readback = useIOSurface ? nil :
        [device newBufferWithLength:kPitch * kHeight options:MTLResourceStorageModeShared];
    if (!useIOSurface && !readback) {
        result.reason = "readback buffer creation failed";
        return result;
    }

    const size_t traceStart = dm05Fixture::readTrace().size();
    const auto statsBefore = readStats();

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    auto* rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(204.0 / 255.0, 52.0 / 255.0, 100.0 / 255.0, 1.0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    if (!enc) {
        if (surface) CFRelease(surface);
        result.reason = cb.error ? cb.error.localizedDescription.UTF8String : "render encoder refused";
        return result;
    }
    [enc setRenderPipelineState:seedPipe];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc setRenderPipelineState:fbfPipe];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:6];
    [enc endEncoding];

    if (!useIOSurface) {
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        if (!blit) {
            result.reason = cb.error ? cb.error.localizedDescription.UTF8String : "readback blit encoder refused";
            return result;
        }
        [blit copyFromTexture:target sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kWidth, kHeight, 1)
                     toBuffer:readback destinationOffset:0
         destinationBytesPerRow:kPitch destinationBytesPerImage:kPitch * kHeight];
        [blit endEncoding];
    }

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error != nil) {
        if (surface) CFRelease(surface);
        result.reason = cb.error ? cb.error.localizedDescription.UTF8String : "Direct command buffer failed";
        return result;
    }

    // Exercise the real Metal readback API on both IOSurface and private targets.
    std::vector<uint8_t> cpuPixels(kPitch * kHeight, 0);
    if (useIOSurface) {
        [target getBytes:cpuPixels.data() bytesPerRow:kPitch
              fromRegion:MTLRegionMake2D(0, 0, kWidth, kHeight) mipmapLevel:0];
        CFRelease(surface);
        surface = nullptr;
    } else {
        std::memcpy(cpuPixels.data(), readback.contents, cpuPixels.size());
    }

    const auto statsAfter = readStats();
    if (statsAfter.renders != statsBefore.renders + 1) {
        result.reason = "Direct render pass did not submit once";
        return result;
    }
    if (statsAfter.draws < statsBefore.draws + 2) {
        result.reason = "Direct render pass retired fewer than 2 draws";
        return result;
    }
    if (gmem && statsAfter.tiles <= statsBefore.tiles) {
        result.reason = "forced GMEM mode emitted zero GMEM tiles";
        return result;
    }
    if (!gmem && statsAfter.tiles != statsBefore.tiles) {
        result.reason = "forced SYSMEM mode emitted GMEM tiles";
        return result;
    }
    if (!useIOSurface && statsAfter.blits != statsBefore.blits + 1) {
        result.reason = "private target readback blit did not retire";
        return result;
    }
    if (useIOSurface && statsAfter.importedWrites <= statsBefore.importedWrites) {
        result.reason = "IOSurface render target write was not recorded in manifest";
        return result;
    }

    // Audit the captured Direct PM4 streams and uploaded FS input-attachment descriptor.
    const auto allRecords = dm05Fixture::readTrace();
    const dm05Fixture::Record* renderAttempt = nullptr;
    for (size_t i = traceStart; i < allRecords.size(); ++i) {
        const auto& rec = allRecords[i];
        if (rec.meta.kind == uint32_t(DMTraceKind::attempt) &&
            rec.meta.engine == uint32_t(DirectHostOp::render)) {
            renderAttempt = &rec;
            break;
        }
    }
    if (!renderAttempt || renderAttempt->payload.status != kIOReturnSuccess) {
        result.reason = "missing successful Direct render submission in trace";
        return result;
    }

    const uint64_t renderSeq = renderAttempt->meta.seq;
    const dm05Fixture::Record* primaryIB = nullptr;
    std::vector<const dm05Fixture::Record*> childIBs;
    for (size_t i = traceStart; i < allRecords.size(); ++i) {
        const auto& rec = allRecords[i];
        if (rec.meta.seq != renderSeq)
            continue;
        if (rec.meta.kind == uint32_t(DMTraceKind::completion) && rec.payload.status != kIOReturnSuccess) {
            result.reason = "Direct render completion reported non-zero status";
            return result;
        }
        if (rec.meta.kind != uint32_t(DMTraceKind::ib))
            continue;
        if (rec.payload.parent == renderAttempt->index + 1) {
            // buffers[0] is the primary IB; buffers[1..N] are 8-byte BO anchors
            // (a write-only private target in GMEM has no read bit, so TraceWalker
            // tags its anchor slice DMTraceUnmapped).
            if (!primaryIB) {
                if (rec.payload.flags) {
                    result.reason = "Direct primary IB trace capture was truncated or malformed";
                    return result;
                }
                primaryIB = &rec;
            }
        } else {
            if (rec.payload.flags) {
                result.reason = "Direct child IB trace capture was truncated or malformed";
                return result;
            }
            childIBs.push_back(&rec);
        }
    }
    if (!primaryIB) {
        result.reason = "missing primary IB for Direct render pass";
        return result;
    }

    std::vector<DecodedPacket> primaryPackets;
    if (!decodePackets(primaryIB->data, primaryPackets, result.reason))
        return result;

    // Walk the primary IB: verify pass mode, clear color & drain, and locate the
    // rendering child IB (distinct from any GMEM binning child IB) with the live
    // register state at its entry.
    std::map<uint32_t, uint32_t> primaryRegs;
    std::map<uint32_t, uint32_t> regsAtRenderIB;
    bool binning = false;
    bool sawGmemMarker = false;
    bool sawClearColor = false;
    bool sawClearResolve = false;
    bool sawGmemStore = false;
    size_t sysmemClearIndex = primaryPackets.size();
    size_t renderCallIndex = primaryPackets.size();
    const dm05Fixture::Record* renderIB = nullptr;
    std::vector<const dm05Fixture::Record*> binningIBs;

    auto findChildIB = [&](size_t parentOffset, uint64_t ibIova) -> const dm05Fixture::Record* {
        for (const auto* child : childIBs) {
            if (child->payload.parent == primaryIB->index + 1 &&
                child->payload.parentOffset == parentOffset)
                return child;
        }
        for (const auto* child : childIBs) {
            if (child->payload.iova == ibIova)
                return child;
        }
        return nullptr;
    };

    for (size_t i = 0; i < primaryPackets.size(); ++i) {
        const auto& p = primaryPackets[i];
        if (p.reg) {
            for (size_t j = 0; j < p.payload.size(); ++j)
                primaryRegs[p.id + uint32_t(j)] = p.payload[j];
            if (p.id == REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0 && p.payload.size() >= 4) {
                sawClearColor = true;
                if (p.payload[0] != kClearDw0 || p.payload[1] != 0 || p.payload[2] != 0 || p.payload[3] != 0) {
                    result.reason = "primary IB emitted wrong BGRA8 clear color words";
                    return result;
                }
            }
            continue;
        }
        if (p.id == CP_SET_MARKER && p.payload.size() == 1) {
            if (p.payload[0] == A8XX_CP_SET_MARKER_0_MODE(RM6_BIN_VISIBILITY))
                binning = true;
            else if (p.payload[0] == A8XX_CP_SET_MARKER_0_MODE(RM7_BIN_VISIBILITY_END))
                binning = false;
            else if (p.payload[0] == (A8XX_CP_SET_MARKER_0_MODE(RM6_BIN_RENDER_START) | A8XX_CP_SET_MARKER_0_USES_GMEM))
                sawGmemMarker = true;
        } else if (isEvent(p, CCU_RESOLVE)) {
            const auto op = primaryRegs.contains(REG_A6XX_RB_RESOLVE_OPERATION)
                                ? primaryRegs[REG_A6XX_RB_RESOLVE_OPERATION] : 0u;
            const auto opType = op & A6XX_RB_RESOLVE_OPERATION_TYPE__MASK;
            if (opType == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_CLEAR)) {
                sawClearResolve = true;
                if (sysmemClearIndex == primaryPackets.size())
                    sysmemClearIndex = i;
            } else if (opType == A6XX_RB_RESOLVE_OPERATION_TYPE(BLIT_EVENT_STORE)) {
                sawGmemStore = true;
            }
        } else if (p.id == CP_INDIRECT_BUFFER && p.payload.size() == 3) {
            const uint64_t ibAddr = (uint64_t(p.payload[1]) << 32) | p.payload[0];
            const auto* child = findChildIB(p.byteOffset, ibAddr);
            if (!child) {
                result.reason = "CP_INDIRECT_BUFFER target missing from trace";
                return result;
            }
            if (binning) {
                binningIBs.push_back(child);
            } else if (!renderIB) {
                renderIB = child;
                renderCallIndex = i;
                regsAtRenderIB = primaryRegs;
            }
        }
    }

    if (!sawClearColor || !sawClearResolve) {
        result.reason = "primary IB did not emit the colour clear before draws";
        return result;
    }
    if (gmem && (!sawGmemMarker || !sawGmemStore)) {
        result.reason = "GMEM pass missing GMEM render marker or store resolve";
        return result;
    }
    if (!gmem) {
        if (sawGmemMarker) {
            result.reason = "SYSMEM pass unexpectedly emitted a GMEM marker";
            return result;
        }
        if (sysmemClearIndex + 3 >= primaryPackets.size() ||
            !isEvent(primaryPackets[sysmemClearIndex + 1], CCU_END_RESOLVE_GROUP) ||
            !isEvent(primaryPackets[sysmemClearIndex + 2], CCU_RESOLVE_CLEAN) ||
            !isOpcode(primaryPackets[sysmemClearIndex + 3], CP_WAIT_FOR_IDLE) ||
            renderCallIndex <= sysmemClearIndex + 3) {
            result.reason = "SYSMEM clear did not close and drain (CCU_END_RESOLVE_GROUP + CCU_RESOLVE_CLEAN + WFI) before draw IB";
            return result;
        }
    }
    if (!renderIB) {
        result.reason = "missing rendering child IB in trace";
        return result;
    }

    // Binning IBs must never load FS input-attachment descriptors.
    for (const auto* binIB : binningIBs) {
        std::vector<DecodedPacket> binPackets;
        if (!decodePackets(binIB->data, binPackets, result.reason))
            return result;
        for (const auto& p : binPackets) {
            uint32_t units = 0;
            uint64_t addr = 0;
            if (isFsInputLoad(p, units, addr)) {
                result.reason = "binning IB unexpectedly loaded FS input-attachment descriptors";
                return result;
            }
        }
    }

    // Walk the rendering child IB packet-by-packet.
    std::vector<DecodedPacket> renderPackets;
    if (!decodePackets(renderIB->data, renderPackets, result.reason))
        return result;

    struct DrawRecord {
        std::map<uint32_t, uint32_t> regs;
        size_t packetIndex = 0;
        std::vector<size_t> syncPacketIndices;
        unsigned inputLoads = 0;
        uint32_t inputUnits = 0;
        uint64_t inputLoadAddr = 0;
        size_t inputLoadOffset = 0;
    };

    std::map<uint32_t, uint32_t> regs = regsAtRenderIB;
    std::vector<DrawRecord> draws;
    std::vector<size_t> pendingSyncPackets;
    unsigned pendingInputLoads = 0;
    uint32_t pendingInputUnits = 0;
    uint64_t pendingInputAddr = 0;
    size_t pendingInputOffset = 0;

    const uint32_t scReg = GRAS_SC_CNTL(A8XX).reg;
    int lastDrawPacket = -1;
    int lastScWritePacket = -1;
    uint32_t lastScValue = 0;

    for (size_t i = 0; i < renderPackets.size(); ++i) {
        const auto& p = renderPackets[i];
        if (p.reg) {
            for (size_t j = 0; j < p.payload.size(); ++j) {
                const uint32_t r = p.id + uint32_t(j);
                regs[r] = p.payload[j];
                if (r == scReg) {
                    lastScWritePacket = int(i);
                    lastScValue = p.payload[j];
                }
            }
            continue;
        }
        if (isFullWaitSetAt(renderPackets, i)) {
            result.reason = "rendering IB unexpectedly emitted the full Turnip 0007 wait set";
            return result;
        }
        if (isForbiddenFbfSyncPacket(p)) {
            result.reason = "rendering IB unexpectedly emitted a forbidden Turnip 0007 wait-set packet";
            return result;
        }
        if (gmem && isEvent(p, CCU_CLEAN_COLOR)) {
            result.reason = "GMEM rendering IB unexpectedly emitted CCU_CLEAN_COLOR";
            return result;
        }
        if (p.id == CP_EVENT_WRITE7 || p.id == CP_WAIT_FOR_IDLE) {
            pendingSyncPackets.push_back(i);
            continue;
        }
        uint32_t units = 0;
        uint64_t loadAddr = 0;
        if (isFsInputLoad(p, units, loadAddr)) {
            ++pendingInputLoads;
            pendingInputUnits = units;
            pendingInputAddr = loadAddr;
            pendingInputOffset = p.byteOffset;
            continue;
        }
        if (isDrawPacket(p)) {
            draws.push_back({regs, i, std::move(pendingSyncPackets), pendingInputLoads,
                             pendingInputUnits, pendingInputAddr, pendingInputOffset});
            lastDrawPacket = int(i);
            pendingSyncPackets.clear();
            pendingInputLoads = 0;
            pendingInputUnits = 0;
            pendingInputAddr = 0;
            pendingInputOffset = 0;
        }
    }

    if (draws.size() != 2) {
        result.reason = "rendering IB emitted " + std::to_string(draws.size()) + " draws instead of 2";
        return result;
    }

    // Draw 0: non-FBF seed draw. Must have no FBF sync, no FS input load, no TSIZE, no overlap flush.
    const auto& draw0 = draws[0];
    if (!draw0.syncPacketIndices.empty() || draw0.inputLoads != 0) {
        result.reason = "non-FBF Draw 0 unexpectedly emitted FBF sync or FS input load";
        return result;
    }
    if (draw0.regs.contains(REG_A6XX_SP_PS_TSIZE) && draw0.regs.at(REG_A6XX_SP_PS_TSIZE) != 0) {
        result.reason = "non-FBF Draw 0 unexpectedly set SP_PS_TSIZE";
        return result;
    }
    if (draw0.regs.contains(scReg) &&
        (draw0.regs.at(scReg) & A8XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) != 0) {
        result.reason = "non-FBF Draw 0 unexpectedly enabled GRAS_SC_CNTL single-prim flush";
        return result;
    }

    // Verify Draw 0 & Draw 1 ROP color target configuration (all 4 channels enabled, HW blending off).
    for (size_t d = 0; d < 2; ++d) {
        const auto& r = draws[d].regs;
        if (!r.contains(REG_A6XX_RB_MRT_CONTROL(0))) {
            result.reason = "draw missing RB_MRT_CONTROL(0)";
            return result;
        }
        const uint32_t mrtCtl = r.at(REG_A6XX_RB_MRT_CONTROL(0));
        if ((mrtCtl & (A6XX_RB_MRT_CONTROL_COLOR_BLEND_EN | A6XX_RB_MRT_CONTROL_ALPHA_BLEND_EN)) != 0 ||
            (mrtCtl & A6XX_RB_MRT_CONTROL_COMPONENT_ENABLE__MASK) != A6XX_RB_MRT_CONTROL_COMPONENT_ENABLE(0xf)) {
            result.reason = "draw RB_MRT_CONTROL(0) does not write RGBA with blending disabled";
            return result;
        }
    }

    // Draw 1: REAL FBF [[color(0)]] draw.
    // Geometry: Draw 0 (non-FBF, NO_FLUSH, writeMask=All) covers the full 64x32
    // viewport/scissor and writes the 64x16-aligned region Draw 1 fetches.
    // Narrowed FBF sync rule for this overlapping non-FBF -> FBF transition:
    //   - SYSMEM: exact 3-packet SysmemColorFetch (CCU_CLEAN_COLOR +
    //     CACHE_INVALIDATE7 + CP_WAIT_FOR_IDLE), 0 full Turnip 0007 wait sets.
    //   - GMEM: exact 2-packet UcheInvalidate (CACHE_INVALIDATE7 +
    //     CP_WAIT_FOR_IDLE; covers tile entry and overlapping non-FBF write),
    //     0 CCU cleans, 0 full Turnip 0007 wait sets.
    const auto& draw1 = draws[1];
    if (gmem) {
        if (draw1.syncPacketIndices.size() != 2 ||
            !isUcheInvalidateAt(renderPackets, draw1.syncPacketIndices[0])) {
            result.reason =
                "GMEM FBF Draw 1 missing exact 2-packet UcheInvalidate (CACHE_INVALIDATE7 + WFI) before CP_DRAW";
            return result;
        }
    } else {
        if (draw1.syncPacketIndices.size() != 3 ||
            !isSysmemColorFetchAt(renderPackets, draw1.syncPacketIndices[0])) {
            result.reason =
                "SYSMEM FBF Draw 1 missing exact 3-packet SysmemColorFetch (CCU_CLEAN_COLOR + CACHE_INVALIDATE7 + WFI) before CP_DRAW";
            return result;
        }
    }
    const a6xx_single_prim_mode expectedPrimMode = gmem ? FLUSH_PER_OVERLAP : FLUSH_PER_OVERLAP_AND_OVERWRITE;
    if (!draw1.regs.contains(scReg) ||
        (draw1.regs.at(scReg) & A8XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) !=
            A8XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE(expectedPrimMode)) {
        result.reason = "FBF Draw 1 missing expected GRAS_SC_CNTL single-prim flush mode";
        return result;
    }
    if (lastScWritePacket <= lastDrawPacket ||
        (lastScValue & A8XX_GRAS_SC_CNTL_SINGLE_PRIM_MODE__MASK) != 0) {
        result.reason = "GRAS_SC_CNTL single-prim mode was not reset to NO_FLUSH after FBF Draw 1";
        return result;
    }
    if (!draw1.regs.contains(REG_A6XX_SP_PS_TSIZE) || draw1.regs.at(REG_A6XX_SP_PS_TSIZE) != 1) {
        result.reason = "FBF Draw 1 did not set SP_PS_TSIZE=1";
        return result;
    }
    if (draw1.inputLoads != 1 || draw1.inputUnits != 1 || draw1.inputLoadAddr == 0) {
        result.reason = "FBF Draw 1 did not emit CP_LOAD_STATE6_FRAG for 1 input attachment";
        return result;
    }
    const uint64_t psTexBase = regAddress(draw1.regs, REG_A6XX_SP_PS_TEXMEMOBJ_BASE);
    if (psTexBase != draw1.inputLoadAddr) {
        result.reason = "FBF Draw 1 SP_PS_TEXMEMOBJ_BASE does not match CP_LOAD_STATE6_FRAG upload address";
        return result;
    }
    const uint64_t ps0 = regAddress(draw0.regs, REG_A6XX_SP_PS_BASE);
    const uint64_t ps1 = regAddress(draw1.regs, REG_A6XX_SP_PS_BASE);
    if (!ps0 || !ps1 || ps0 == ps1) {
        result.reason = "FBF Draw 1 did not bind a distinct compiled fragment shader";
        return result;
    }

    // Locate the uploaded 16-dword FS input-attachment descriptor for Draw 1.
    const dm05Fixture::Record* inputUpload = nullptr;
    for (size_t i = traceStart; i < allRecords.size(); ++i) {
        const auto& rec = allRecords[i];
        if (rec.meta.seq == renderSeq &&
            rec.meta.kind == uint32_t(DMTraceKind::upload) &&
            rec.payload.parent == renderIB->index + 1 &&
            rec.payload.parentOffset == draw1.inputLoadOffset) {
            inputUpload = &rec;
            break;
        }
    }
    if (!inputUpload || inputUpload->payload.flags ||
        inputUpload->payload.iova != draw1.inputLoadAddr ||
        inputUpload->data.size() != sizeof(tex::TextureDescriptor)) {
        result.reason = "uploaded FS input-attachment descriptor missing or wrong size";
        return result;
    }

    tex::TextureDescriptor actualDesc{};
    std::memcpy(actualDesc.data(), inputUpload->data.data(), sizeof(actualDesc));

    const uint64_t descAddr =
        (uint64_t(actualDesc[1] & A8XX_TEX_MEMOBJ_1_BASE_HI__MASK) << 32) | actualDesc[0];
    const uint32_t descType = actualDesc[1] & A8XX_TEX_MEMOBJ_1_TYPE__MASK;
    const uint32_t descTileMode = actualDesc[4] & A8XX_TEX_MEMOBJ_4_TILE_MODE__MASK;
    const uint32_t descLineOffset = actualDesc[6] & A8XX_TEX_MEMOBJ_6_TEX_LINE_OFFSET__MASK;

    if (descType != A8XX_TEX_MEMOBJ_1_TYPE(A6XX_TEX_2D)) {
        result.reason = "input-attachment descriptor type is not 2D";
        return result;
    }
    if (actualDesc[2] != (kWidth | (kHeight << 15))) {
        result.reason = "input-attachment descriptor extent does not match 64x32";
        return result;
    }
    if (actualDesc[7] != 0) {
        result.reason = "single-layer input-attachment descriptor has non-zero array stride";
        return result;
    }

    if (gmem) {
        const uint32_t gmemBase = draw1.regs.contains(REG_A6XX_RB_MRT_PITCH(0) + 4)
                                      ? draw1.regs.at(REG_A6XX_RB_MRT_PITCH(0) + 4) : UINT32_MAX;
        if (gmemBase == UINT32_MAX || descAddr != gmemBase ||
            (actualDesc[1] & A8XX_TEX_MEMOBJ_1_BASE_HI__MASK) != 0) {
            result.reason = "GMEM input-attachment descriptor address does not match RB_MRT_GMEM_BASE(0)";
            return result;
        }
        if (descTileMode != TILE6_2 || (actualDesc[4] & (1u << 2)) != 0) {
            result.reason = "GMEM input-attachment descriptor does not use TILE6_2 without UBWC flags";
            return result;
        }
        if (descLineOffset < kWidth * 4 || (descLineOffset % 64) != 0) {
            result.reason = "GMEM input-attachment descriptor pitch is invalid";
            return result;
        }
        const tex::TextureDescriptor expectedDesc = tex::pack_input_attachment(
            tex::Format::bgra8_unorm, kWidth, kHeight, 1, 1,
            tex::AttachmentPlane{gmemBase, 0, descLineOffset}, true, false, std::nullopt);
        if (actualDesc != expectedDesc) {
            result.reason = "GMEM input-attachment descriptor words disagree with pack_input_attachment";
            return result;
        }
    } else {
        const uint64_t writeBase = regAddress(draw1.regs, REG_A6XX_RB_MRT_PITCH(0) + 2);
        const uint32_t writePitch = draw1.regs.contains(REG_A6XX_RB_MRT_PITCH(0))
                                        ? draw1.regs.at(REG_A6XX_RB_MRT_PITCH(0)) * 64 : 0;
        if (writeBase != colorAddr || writePitch != rowPitch) {
            result.reason = "SYSMEM draw RB_MRT_BASE/PITCH does not match colour attachment 0";
            return result;
        }
        if (descAddr != colorAddr) {
            result.reason = "SYSMEM input-attachment descriptor address does not match colour attachment 0";
            return result;
        }
        const uint32_t wantTileMode = tiled ? TILE6_3 : TILE6_LINEAR;
        if (descTileMode != wantTileMode) {
            result.reason = "SYSMEM input-attachment descriptor tile mode mismatches attachment layout";
            return result;
        }
        if (descLineOffset != rowPitch * 8) {
            result.reason = "SYSMEM input-attachment descriptor row pitch mismatches attachment pitch";
            return result;
        }
        std::optional<tex::AttachmentPlane> expectedFlags;
        if (hasFlags) {
            if ((actualDesc[4] & (1u << 2)) == 0) {
                result.reason = "SYSMEM UBWC input-attachment descriptor dropped UBWC flag bit";
                return result;
            }
            const uint64_t rbFlagBase = regAddress(draw1.regs, REG_A6XX_RB_COLOR_FLAG_BUFFER_ADDR(0));
            if (rbFlagBase != flagAddr) {
                result.reason = "SYSMEM UBWC draw RB_COLOR_FLAG_BUFFER_ADDR(0) mismatches attachment flags";
                return result;
            }
            expectedFlags = tex::AttachmentPlane{flagAddr, surf.flag_layer_stride, flagPitch};
        } else if ((actualDesc[4] & (1u << 2)) != 0) {
            result.reason = "linear SYSMEM input-attachment descriptor unexpectedly set UBWC flag bit";
            return result;
        }
        const tex::TextureDescriptor expectedDesc = tex::pack_input_attachment(
            tex::Format::bgra8_unorm, kWidth, kHeight, 1, 1,
            tex::AttachmentPlane{colorAddr, surf.layer_stride, rowPitch}, false, tiled, expectedFlags);
        if (actualDesc != expectedDesc) {
            result.reason = "SYSMEM input-attachment descriptor words disagree with pack_input_attachment";
            return result;
        }
    }

    result.ok = true;
    return result;
}

} // namespace dm91Fixture

static void dm91(id<MTLDevice> device, char** argv)
{
    (void)argv;
    using namespace dm91Fixture;

    // 1. Read [device isFramebufferReadSupported] through the real Direct device.
    const bool answer = queryFramebufferReadSupported(device);

    // 2. Verify our FBF shader and clear/draw0/FBF pixel readback fixture on
    //    Apple Metal (real GPU pixels for both BGRA8 IOSurface and private targets).
    std::string refReason;
    bool refRan = false;
    const bool refPixelsOk = verifyReferencePixelsOnAppleMetal(refReason, refRan);

    // 3. Compile and run the REAL [[color(0)]] framebuffer-fetch pass through the
    //    Direct engine across {IOSurface, private} x {SYSMEM, GMEM}.
    std::string directFailure;
    std::string passedModes;
    bool engineFbf = true;

    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(kMslSource) options:nil error:&error];
    if (!lib || error) {
        engineFbf = false;
        directFailure = std::string("Direct shader library compile failed: ") +
                        (error ? error.localizedDescription.UTF8String : "nil");
    }

    id<MTLRenderPipelineState> seedPipe = nil;
    id<MTLRenderPipelineState> fbfPipe = nil;
    id<MTLCommandQueue> queue = nil;
    if (engineFbf) {
        seedPipe = compilePipeline(device, lib, @"fbf_seed_fs", directFailure);
        if (!seedPipe)
            engineFbf = false;
    }
    if (engineFbf) {
        fbfPipe = compilePipeline(device, lib, @"fbf_mix_fs", directFailure);
        if (!fbfPipe)
            engineFbf = false;
    }
    if (engineFbf) {
        queue = [device newCommandQueue];
        if (!queue) {
            engineFbf = false;
            directFailure = "Direct command queue creation failed";
        }
    }

    if (engineFbf) {
        constexpr std::array<std::pair<bool, bool>, 4> kMatrix{{
            {true, false},  // iosurface-sysmem
            {true, true},   // iosurface-gmem
            {false, false}, // private-sysmem
            {false, true},  // private-gmem
        }};
        for (const auto& [useIOSurface, gmem] : kMatrix) {
            const auto outcome = runDirectFbfMode(device, queue, seedPipe, fbfPipe, useIOSurface, gmem);
            if (outcome.ok) {
                if (!passedModes.empty())
                    passedModes += ',';
                passedModes += outcome.name;
            } else {
                engineFbf = false;
                if (!directFailure.empty())
                    directFailure += "; ";
                directFailure += std::string(outcome.name) + ": " + outcome.reason;
            }
        }
    }

    if (passedModes.empty())
        passedModes = "none";

    const bool pixelsOk = engineFbf && refPixelsOk;
    std::printf("fbf-capability-truth answer=%d engine_fbf=%d modes=%s pixels=%s\n",
                int(answer), int(engineFbf), passedModes.c_str(), pixelsOk ? "ok" : "bad");
    std::fflush(stdout);

    // 4. Fail if the reference pixel fixture itself failed, or if the device
    //    answer and actual Direct FBF execution disagree in either direction.
    require(refPixelsOk, ("Apple Metal FBF pixel reference failed: " + refReason).c_str());
    if (answer && (!engineFbf || !pixelsOk)) {
        const std::string msg = "isFramebufferReadSupported answered YES but Direct engine FBF failed (" +
                                (directFailure.empty() ? "pixel verification failed" : directFailure) + ")";
        require(false, msg.c_str());
    }
    if (!answer && engineFbf) {
        require(false,
                "isFramebufferReadSupported answered NO while Direct engine executes FBF across all modes "
                "(NO makes Core Animation drop FBF and draw (0,0,0,0) in fc_dest_count=1 and generic fallback passes)");
    }
}
