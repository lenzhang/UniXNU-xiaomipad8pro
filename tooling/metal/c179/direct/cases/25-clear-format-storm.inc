/* SPDX-License-Identifier: MIT */
// Enumerate the canonical catalog, not a hand-maintained list of Metal formats.

} // namespace
#include "tex/FormatCaps.hpp"
#include <malloc/malloc.h>
#if __has_feature(address_sanitizer)
#include <sanitizer/allocator_interface.h>
#endif
namespace {

namespace dm25Fixture {

using Words = std::array<uint32_t, 4>;

std::array<double, 4> input(const tex::FormatCaps& row)
{
    if (row.numeric == tex::Numeric::Uint)
        return {1, 2, 300, 1};
    if (row.numeric == tex::Numeric::Sint)
        return {-2, 3, 130, 1};
    return {.25, .5, .75, 1};
}

uint32_t unorm(double value, unsigned bits)
{
    return uint32_t(std::round(std::clamp(value, 0., 1.) * ((UINT64_C(1) << bits) - 1)));
}

double eotf(double value)
{
    return value <= .0031308 ? 12.92 * value : 1.055 * std::pow(value, 1. / 2.4) - .055;
}

void lane(Words& out, unsigned index, uint64_t value, unsigned bits, unsigned shift)
{
    const uint64_t mask = bits == 32 ? UINT32_MAX : (UINT64_C(1) << bits) - 1;
    out[shift / 32] |= uint32_t((value & mask) << (shift % 32));
}

uint32_t ufloat(double value, unsigned fraction)
{
    if (value <= 0)
        return 0;
    const int exponent = std::max(-14, std::ilogb(value));
    return ((exponent + 14) << fraction) +
           uint32_t(std::floor(std::ldexp(value, int(fraction) - exponent)));
}

// Independent Metal/Hardware quantization model, for inputs that float and
// binary16 hold exactly: the small floats truncate and the XR codes round to
// even, as Apple's driver does (tooling/metal/probes/clearconv). This does
// not call rop::pack_clear, so deleting a production clear case cannot make
// the expected words disappear along with the actual words.
Words referenceClear(const tex::FormatCaps& row)
{
    using F = tex::Format;
    using N = tex::Numeric;
    auto c = input(row);
    if (row.numeric == N::Srgb)
        for (unsigned i = 0; i < 3; ++i)
            c[i] = eotf(c[i]);
    const auto un = [&](unsigned i, unsigned bits) { return unorm(c[i], bits); };
    switch (row.key) {
    case F::a8_unorm: return {un(3, 8)};
    case F::b5g6r5_unorm: return {un(0, 5) | un(1, 6) << 5 | un(2, 5) << 11};
    case F::a1bgr5_unorm: case F::bgr5a1_unorm:
        return {un(0, 5) | un(1, 5) << 5 | un(2, 5) << 10 | un(3, 1) << 15};
    case F::abgr4_unorm: return {un(0, 4) | un(1, 4) << 4 | un(2, 4) << 8 | un(3, 4) << 12};
    case F::rgb10a2_unorm: case F::bgr10a2_unorm:
        return {un(0, 10) | un(1, 10) << 10 | un(2, 10) << 20 | un(3, 2) << 30};
    case F::rgb10a2_uint: {
        Words out{};
        for (unsigned i = 0; i < 4; ++i)
            lane(out, i, uint64_t(c[i]), i == 3 ? 2 : 10, i * 10);
        return out;
    }
    case F::rg11b10_float:
        return {ufloat(c[0], 6) | ufloat(c[1], 6) << 11 | ufloat(c[2], 5) << 22};
    case F::rgb9e5_float: {
        for (unsigned i = 0; i < 3; ++i)
            c[i] = std::clamp(c[i], 0., 65408.);
        const double peak = std::max({c[0], c[1], c[2]});
        const int exponent = peak ? std::max(-15, 1 + std::ilogb(peak)) : -15;
        const auto channel = [&](double value) { return uint32_t(std::floor(std::ldexp(value, 9 - exponent))); };
        return {channel(c[0]) | channel(c[1]) << 9 | channel(c[2]) << 18 | uint32_t(exponent + 15) << 27};
    }
    case F::bgr10_xr: case F::bgr10_xr_srgb:
    case F::bgra10_xr: case F::bgra10_xr_srgb: {
        if (row.key == F::bgr10_xr_srgb || row.key == F::bgra10_xr_srgb)
            for (unsigned i = 0; i < 3; ++i)
                c[i] = eotf(c[i]);
        const auto xr = [](double value) {
            return uint32_t(std::clamp(std::nearbyint(value * 510 + 384), 0., 1023.));
        };
        if (row.key == F::bgr10_xr || row.key == F::bgr10_xr_srgb)
            return {xr(c[0]) | xr(c[1]) << 10 | xr(c[2]) << 20};
        return {xr(c[2]) << 6 | xr(c[1]) << 22, xr(c[0]) << 6 | xr(c[3]) << 22};
    }
    default: break;
    }

    Words out{};
    const auto& info = tex::format_info(row.key);
    const unsigned bits = row.bytes * 8 / info.channels;
    const uint64_t mask = bits == 32 ? UINT32_MAX : (UINT64_C(1) << bits) - 1;
    for (unsigned i = 0; i < info.channels; ++i) {
        uint64_t value = 0;
        switch (row.numeric) {
        case N::Unorm: case N::Srgb: value = un(i, bits); break;
        case N::Snorm: {
            const int64_t maximum = int64_t(mask >> 1);
            value = uint64_t(int64_t(std::round(std::clamp(c[i], -1., 1.) * maximum)));
            break;
        }
        case N::Sint: {
            const int64_t maximum = int64_t(mask >> 1);
            value = uint64_t(int64_t(std::clamp(c[i], double(-maximum - 1), double(maximum))));
            break;
        }
        case N::Uint: value = uint64_t(std::clamp(c[i], 0., double(mask))); break;
        case N::Float:
            value = bits == 16 ? std::bit_cast<uint16_t>(_Float16(c[i])) : std::bit_cast<uint32_t>(float(c[i]));
            break;
        default: require(false, "unexpected numeric class in render-native clear catalog");
        }
        lane(out, i, value, bits, i * bits);
    }
    return out;
}

Words submittedClear(size_t firstRecord)
{
    const auto records = dm05Fixture::readTrace();
    Words clear{};
    bool found = false;
    for (size_t index = firstRecord; index < records.size(); ++index) {
        const auto& record = records[index];
        if (record.meta.kind != uint32_t(DMTraceKind::ib) || record.data.size() % 4)
            continue;
        std::vector<uint32_t> words(record.data.size() / 4);
        std::memcpy(words.data(), record.data.data(), record.data.size());
        for (size_t i = 0; i < words.size();) {
            const auto header = words[i++];
            const bool reg = pkt_is_type4(header);
            require(reg || pkt_is_type7(header), "invalid packet in clear-format trace");
            const auto count = reg ? type4_pkt_size(header) : type7_pkt_size(header);
            require(count <= words.size() - i, "truncated packet in clear-format trace");
            if (reg && type4_pkt_offset(header) == REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0) {
                require(count >= 4 && !found, "clear pass did not emit exactly one four-word clear");
                std::copy_n(words.begin() + i, 4, clear.begin());
                found = true;
            }
            i += count;
        }
    }
    require(found, "clear pass emitted no RB clear color");
    return clear;
}

size_t mallocInUse()
{
#if __has_feature(address_sanitizer)
    // Count live allocations without the sanitizer's allocator overhead.
    return __sanitizer_get_current_allocated_bytes();
#else
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    return stats.size_in_use;
#endif
}

class StderrCapture {
    std::unique_ptr<FILE, decltype(&fclose)> file{tmpfile(), fclose};
    int saved = -1;
public:
    StderrCapture()
    {
        require(file && fflush(stderr) == 0, "open clear-storm log capture");
        saved = dup(STDERR_FILENO);
        require(saved >= 0 && dup2(fileno(file.get()), STDERR_FILENO) >= 0, "capture clear-storm stderr");
    }
    ~StderrCapture()
    {
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);
    }
    std::string str()
    {
        require(fflush(stderr) == 0 && fseek(file.get(), 0, SEEK_SET) == 0, "read clear-storm log");
        std::string out;
        char line[1024];
        while (fgets(line, sizeof(line), file.get()))
            out += line;
        return out;
    }
};

} // namespace dm25Fixture

static void dm25(id<MTLDevice> device, char** argv)
{
    using namespace dm25Fixture;
    const auto queue = [device newCommandQueue];
    id<MTLTexture> validTexture = nil;
    unsigned formats = 0;
    for (const auto& row : tex::caps_table) {
        if (row.render != tex::Path::native || !(row.aspects & uint8_t(tex::AspectMask::color)))
            continue;
        ++formats;
        const auto metal = MTLPixelFormat(tex::format_info(row.key).metal);
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:metal width:8 height:8 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageRenderTarget;
        auto* texture = [device newTextureWithDescriptor:desc];
        require(texture != nil, "render-native catalog row was not texture-renderable");
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        const auto color = input(row);
        pass.colorAttachments[0].clearColor = MTLClearColorMake(color[0], color[1], color[2], color[3]);
        const auto firstRecord = dm05Fixture::readTrace().size();
        const auto command = [queue commandBuffer];
        const auto encoder = [command renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, command.error.localizedDescription.UTF8String ?: "encode render-native clear");
        [encoder endEncoding];
        finish(command);
        const auto expected = referenceClear(row);
        const auto actual = submittedClear(firstRecord);
        if (actual != expected) {
            char message[256];
            std::snprintf(message, sizeof(message),
                "clear words format=%u actual=%08x,%08x,%08x,%08x expected=%08x,%08x,%08x,%08x",
                unsigned(metal), actual[0], actual[1], actual[2], actual[3],
                expected[0], expected[1], expected[2], expected[3]);
            require(false, message);
        }
        if (metal == MTLPixelFormatRGBA8Unorm)
            validTexture = texture;
    }
    require(formats == 55 && validTexture,
            "render-native clear catalog changed; add and verify its colorClear encoding");

    // A sample-only format remains creatable for sampling, but must not be
    // advertised as a render target by either the factory or the heap query.
    auto* unsupportedDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_4x4_LDR
        width:8 height:8 mipmapped:NO];
    unsupportedDesc.storageMode = MTLStorageModeShared;
    unsupportedDesc.usage = MTLTextureUsageRenderTarget;
    require(![device newTextureWithDescriptor:unsupportedDesc] &&
            ![device heapTextureSizeAndAlignWithDescriptor:unsupportedDesc].size,
            "sample-only ASTC was advertised as renderable");
    unsupportedDesc.usage = MTLTextureUsageShaderRead;
    auto* unsupported = [device newTextureWithDescriptor:unsupportedDesc];
    require(unsupported, "sample-only ASTC lost its sampling allocation");
    auto* unsupportedPass = [MTLRenderPassDescriptor renderPassDescriptor];
    unsupportedPass.colorAttachments[0].texture = unsupported;
    unsupportedPass.colorAttachments[0].loadAction = MTLLoadActionClear;
    unsupportedPass.colorAttachments[0].storeAction = MTLStoreActionStore;
    unsupportedPass.colorAttachments[0].clearColor = MTLClearColorMake(.25, .5, .75, 1);

    NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    std::unique_ptr<void, decltype(&dlclose)> plugin(
        dlopen(executable.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL), dlclose);
    using FailureCount = uint64_t (*)() noexcept;
    const auto failures = reinterpret_cast<FailureCount>(dlsym(plugin.get(), "_ZN5piano6direct19total_failure_countEv"));
    require(plugin && failures, "find Direct failure counter for clear storm");

    const auto before = readStats();
    const auto failuresBefore = failures();
    const auto mallocBefore = mallocInUse();
    const auto start = std::chrono::steady_clock::now();
    std::string log;
    {
        StderrCapture capture;
        for (unsigned iteration = 0; iteration < 1000; ++iteration) {
            @autoreleasepool {
                const auto command = [queue commandBuffer];
                __block unsigned completions = 0;
                __block bool expectedDomain = false;
                [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
                    expectedDomain = [completed.error.domain isEqualToString:MTLCommandBufferErrorDomain];
                    ++completions;
                }];
                const auto encoder = [command renderCommandEncoderWithDescriptor:unsupportedPass];
                require(!encoder && command.error &&
                        [command.error.domain isEqualToString:MTLCommandBufferErrorDomain],
                        "unsupported clear did not fail its command buffer during recording");
                if (!iteration) {
                    const auto* detail = command.error.localizedDescription.UTF8String;
                    require(std::strstr(detail, "format=204 name=MTLPixelFormatASTC_4x4_LDR") &&
                            std::strstr(detail, "attachment_index=0 width=8 height=8 usage=0x1 storage=shared"),
                            "clear refusal omitted format name, attachment or texture metadata");
                }
                [command commit];
                [command waitUntilCompleted];
                require(command.status == MTLCommandBufferStatusError && completions == 1 && expectedDomain,
                        "unsupported clear did not complete once with a Metal command-buffer error");
            }
        }
        log = capture.str();
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto after = readStats();
    const auto mallocDelta = static_cast<long long>(mallocInUse()) - static_cast<long long>(mallocBefore);
    const auto lines = size_t(std::count(log.begin(), log.end(), '\n'));
    require(failures() == failuresBefore + 1000 && elapsed < std::chrono::seconds(5) &&
            lines <= 2 && log.find("direct-failure first reason=command_buffer_failed") != std::string::npos &&
            log.find("count=10 ") == std::string::npos && log.find("count=100 ") == std::string::npos &&
            log.find("count=1000 ") == std::string::npos,
            "1000 clear refusals exceeded their time or diagnostic bound");
    // The idle transient pool may free the last clear's BOs meanwhile.
    require(after.boAllocatedBytes == before.boAllocatedBytes && after.boMaps == before.boMaps &&
            after.boImports == before.boImports && after.liveBOs <= before.liveBOs &&
            after.liveImports == before.liveImports && after.renders == before.renders,
            "clear refusal performed GPU work or kept GPU resources live");
    require(mallocDelta <= 8 * 1024 * 1024, "clear refusal grew live host allocations past the budget");

    // The same queue and device remain usable after the refusal run.
    auto* validPass = [MTLRenderPassDescriptor renderPassDescriptor];
    validPass.colorAttachments[0].texture = validTexture;
    validPass.colorAttachments[0].loadAction = MTLLoadActionClear;
    validPass.colorAttachments[0].storeAction = MTLStoreActionStore;
    const auto valid = [queue commandBuffer];
    const auto encoder = [valid renderCommandEncoderWithDescriptor:validPass];
    require(encoder, "valid clear was refused after the storm");
    [encoder endEncoding];
    finish(valid);
    require(readStats().renders == after.renders + 1, "valid clear did not submit after the storm");
    std::printf("dm-25: %u render-native clears; 1000 failures in %.3f ms (%.1f us/failure), "
                "malloc delta=%lld bytes, BO/maps/renders delta=0, log lines=%zu\n",
                formats, std::chrono::duration<double, std::milli>(elapsed).count(),
                std::chrono::duration<double, std::micro>(elapsed).count() / 1000,
                mallocDelta, lines);
}
