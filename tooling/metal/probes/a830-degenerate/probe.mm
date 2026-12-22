// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <objc/runtime.h>
#include <sys/sysctl.h>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr NSUInteger width = 64, height = 32;
constexpr NSUInteger small_draw_count = 256, degenerates_per_draw = 192;
constexpr std::array<float, 14> positions{
    -.75f, -.5f, -.25f, -.5f, -.75f, .5f, -.25f, .5f,
    .25f, -.03125f, .5f, -.03125f, .75f, -.03125f,
};
constexpr std::array<uint16_t, 9> control{0, 1, 2, 2, 1, 3, 4, 5, 6};
constexpr std::array<uint16_t, 3> degenerate{4, 4, 6};

constexpr std::array recovery_fields{
    "recoveries ", "reports ", "watchdog ", "failures ", "jobs_failed ",
};
constexpr std::array state_fields{
    "smmu_faults=", "faults_terminated=", "recover_events=", "lost_events=",
};

std::string read_sysctl(const char* name)
{
    std::array<char, 4096> text{};
    size_t size = text.size();
    if (sysctlbyname(name, text.data(), &size, nullptr, 0) != 0) {
        std::perror(name);
        return {};
    }
    return {text.data(), size - (size && text[size - 1] == '\0')};
}

bool same_counters(const std::string& before, const std::string& after, const auto& fields)
{
    bool ok = true;
    for (std::string_view field : fields) {
        const auto read = [field](const std::string& text, uint64_t& value) {
            const auto at = text.find(" " + std::string(field));
            if (at == std::string::npos)
                return false;
            const auto start = text.data() + at + 1 + field.size();
            return std::from_chars(start, text.data() + text.size(), value).ec == std::errc{};
        };
        uint64_t old = 0, now = 0;
        if (!read(before, old) || !read(after, now)) {
            std::fprintf(stderr, "missing GPU counter %.*s\n", int(field.size()), field.data());
            ok = false;
        } else if (old != now) {
            std::fprintf(stderr, "GPU counter %.*s%llu -> %llu\n", int(field.size()), field.data(),
                         (unsigned long long)old, (unsigned long long)now);
            ok = false;
        }
    }
    return ok;
}

bool render(id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline, id<MTLTexture> target,
            id<MTLBuffer> vertex_buffer, id<MTLBuffer> index_buffer, NSUInteger draws,
            NSUInteger index_count, const char* name)
{
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    auto* color = pass.colorAttachments[0];
    color.texture = target;
    color.loadAction = MTLLoadActionClear;
    color.storeAction = MTLStoreActionStore;
    color.clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
    if (!render) {
        std::fprintf(stderr, "%s: render encoder creation failed\n", name);
        return false;
    }
    [render setRenderPipelineState:pipeline];
    [render setVertexBuffer:vertex_buffer offset:0 atIndex:0];
    // Give the stress draws earlier raster work in the same pass.
    if (index_count > control.size()) {
        [render drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6
                            indexType:MTLIndexTypeUInt16 indexBuffer:index_buffer
                    indexBufferOffset:0 instanceCount:32];
    }
    for (NSUInteger i = 0; i < draws; ++i) {
        [render drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:index_count
                            indexType:MTLIndexTypeUInt16 indexBuffer:index_buffer indexBufferOffset:0];
    }
    [render endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) {
        std::fprintf(stderr, "%s: completion status %lu (%s)\n", name,
                     (unsigned long)commands.status, commands.error.description.UTF8String ?: "no error detail");
        return false;
    }
    std::array<uint8_t, width * height * 4> pixels{};
    [target getBytes:pixels.data() bytesPerRow:width * 4
          fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
    for (NSUInteger y = 0; y < height; ++y) {
        for (NSUInteger x = 0; x < width; ++x) {
            const auto* pixel = &pixels[(y * width + x) * 4];
            const uint8_t red = x >= 8 && x < 24 && y >= 8 && y < 24 ? 255 : 0;
            if (pixel[0] || pixel[1] || pixel[2] != red || pixel[3] != 255) {
                std::fprintf(stderr, "%s: pixel (%lu,%lu) is BGRA (%u,%u,%u,%u), expected (0,0,%u,255)\n",
                             name, (unsigned long)x, (unsigned long)y, unsigned(pixel[0]),
                             unsigned(pixel[1]), unsigned(pixel[2]), unsigned(pixel[3]), unsigned(red));
                return false;
            }
        }
    }
    return true;
}

} // namespace

int main(int argc, const char* argv[])
{
    @autoreleasepool {
        const bool tablet = argc == 3 && std::string_view(argv[2]) == "--tablet";
        if (argc != 2 && !tablet) {
            std::fprintf(stderr, "usage: %s draw.metallib [--tablet]\n", argv[0]);
            return 2;
        }
        const auto boot = tablet ? read_sysctl("kern.bootsessionuuid") : std::string{};
        const auto state = tablet ? read_sysctl("machdep.piano_gpu_state") : std::string{};
        const auto recovery = tablet ? read_sysctl("machdep.piano_gpu_recovery") : std::string{};
        if (tablet && (boot.empty() || state.empty() || recovery.empty()))
            return 1;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&error];
        if (!library) {
            std::fprintf(stderr, "Metal device or library unavailable (%s)\n",
                         error.description.UTF8String ?: "no error detail");
            return 1;
        }
        std::printf("device=%s image=%s\n", device.name.UTF8String,
                    class_getImageName([device class]) ?: "unknown");
        auto* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [library newFunctionWithName:@"vertices"];
        descriptor.fragmentFunction = [library newFunctionWithName:@"red"];
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        auto* texture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                        width:width height:height mipmapped:NO];
        texture.storageMode = MTLStorageModeShared;
        texture.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:texture];
        std::vector<uint16_t> indices(control.begin(), control.end());
        for (NSUInteger i = 0; i < small_draw_count * degenerates_per_draw; ++i)
            indices.insert(indices.end(), degenerate.begin(), degenerate.end());
        id<MTLBuffer> index_buffer = [device newBufferWithBytes:indices.data()
            length:indices.size() * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vertex_buffer = [device newBufferWithBytes:positions.data()
            length:sizeof(positions) options:MTLResourceStorageModeShared];
        if (!pipeline || !queue || !target || !index_buffer || !vertex_buffer) {
            std::fprintf(stderr, "Metal setup failed (%s)\n", error.description.UTF8String ?: "no error detail");
            return 1;
        }
        if (!render(queue, pipeline, target, vertex_buffer, index_buffer, 1, control.size(), "control"))
            return 1;
        constexpr unsigned repeats = 32;
        for (unsigned frame = 0; frame < repeats; ++frame) {
            @autoreleasepool {
                if (!render(queue, pipeline, target, vertex_buffer, index_buffer, 1, indices.size(), "single") ||
                    !render(queue, pipeline, target, vertex_buffer, index_buffer, small_draw_count,
                            control.size() + degenerates_per_draw * degenerate.size(), "many"))
                    return 1;
            }
        }
        if (tablet) {
            const auto final_boot = read_sysctl("kern.bootsessionuuid");
            const auto final_state = read_sysctl("machdep.piano_gpu_state");
            const auto final_recovery = read_sysctl("machdep.piano_gpu_recovery");
            const bool state_ok = same_counters(state, final_state, state_fields);
            const bool recovery_ok = same_counters(recovery, final_recovery, recovery_fields);
            if (boot != final_boot) {
                std::fprintf(stderr, "tablet boot session changed\n");
                return 1;
            }
            if (!state_ok || !recovery_ok)
                return 1;
        }
        std::printf("PASS: one control and %u frames each of one large draw and many small draws\n", repeats);
    }
}
