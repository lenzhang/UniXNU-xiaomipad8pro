// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gb71_fixture.hpp"
#include "transport.hpp"

#include "fd6_hw.h"
#include "a8xx_descriptors.xml.h"
#include "compiler/spirv/spirv.h"

#include <cstring>
#include <fstream>
#include <iostream>
#include <numeric>
#include <unordered_map>

using namespace piano::a830;
using namespace piano::a830::gb71;

namespace {

constexpr size_t heap_stride = 16 * 1024;

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void require_equal(std::span<const std::byte> actual, const Bytes& expected, const char* resource)
{
    const auto mismatch = std::ranges::mismatch(actual, expected);
    if (actual.size() != expected.size() || mismatch.in1 != actual.end())
        throw std::runtime_error(std::string(resource) + " differs from the CPU reference at byte " +
                                 std::to_string(mismatch.in1 - actual.begin()));
}

void check_shader(std::string_view entry, std::span<const uint32_t> spirv)
{
    if (entry != "gb_face_tracking" && entry != "gb_feature_matching" && entry != "gb_raw")
        return;
    std::unordered_map<uint32_t, uint32_t> constants;
    unsigned device_barriers = 0, shared_adds = 0;
    auto instructions = spirv.subspan(5);
    while (!instructions.empty()) {
        const unsigned count = instructions.front() >> 16;
        require(count && count <= instructions.size(), "bad SPIR-V instruction size");
        const auto op = instructions.front() & 0xffff;
        const auto args = instructions.subspan(1, count - 1);
        if (op == SpvOpConstant && args.size() == 3)
            constants[args[1]] = args[2];
        if (op == SpvOpControlBarrier && constants.at(args[0]) == SpvScopeWorkgroup &&
            (constants.at(args[2]) & SpvMemorySemanticsUniformMemoryMask) &&
            (constants.at(args[2]) & SpvMemorySemanticsAcquireReleaseMask))
            ++device_barriers;
        if (op == SpvOpAtomicIAdd && constants.at(args[3]) == SpvScopeWorkgroup)
            ++shared_adds;
        instructions = instructions.subspan(count);
    }
    if (entry == "gb_raw")
        require(shared_adds >= 2, "SPIR-V lost signed or unsigned threadgroup atomic add");
    else
        require(device_barriers != 0, "SPIR-V lost the workgroup device-memory barrier");
}

uint32_t gen8_format(PixelFormat format)
{
    switch (format) {
    case PixelFormat::r16_float: return FMT6_16_FLOAT;
    case PixelFormat::r16_uint: return FMT6_16_UINT;
    case PixelFormat::rg16_float: return FMT6_16_16_FLOAT;
    case PixelFormat::rgba8_uint: return FMT6_8_8_8_8_UINT;
    case PixelFormat::r32_float: return FMT6_32_FLOAT;
    case PixelFormat::r32_uint: return FMT6_32_UINT;
    default: throw std::invalid_argument("unexpected fixture format");
    }
}

struct MockTrace {
    const Fixture& fixture;
    const std::vector<Buffer>& buffers;
    const std::vector<Texture2D>& textures;
    size_t dispatched = 0;

    void observe(const detail::MockDispatch& pm4)
    {
        const auto& step = fixture.steps.at(dispatched++);
        require(pm4.local == step.local && pm4.groups == step.groups, "wrong Gen8 dispatch dimensions");
        require(pm4.dependency_barrier == step.dependency, "wrong Gen8 inter-dispatch dependency barrier");
        const auto shared = std::accumulate(step.shared.begin(), step.shared.end(), size_t(0),
            [](size_t sum, const ThreadgroupMemory& memory) { return sum + memory.length; });
        if (shared)
            require(pm4.shared_field >= (shared - 1) / 1024, "dynamic threadgroup memory missing in PM4");
        for (size_t slot = 0; slot < step.buffers.size(); ++slot) {
            const int index = step.buffers[slot];
            if (index >= 0) {
                const auto bytes = buffers[index].contents();
                const auto bound = pm4.arguments[slot].bytes;
                require(bound.data() == bytes.data() && bound.size() == bytes.size(),
                        "wrong Gen8 buffer slot, offset or range");
            }
        }

        for (const int index : step.textures) {
            const auto& texture = textures[index];
            require(std::ranges::any_of(pm4.images, [&](const auto& image) {
                return image.bytes.data() == texture.contents().data() &&
                       image.width == texture.width() && image.height == texture.height() &&
                       image.row_bytes == texture.row_bytes() && image.format == gen8_format(texture.format());
            }), "wrong Gen8 texture descriptor");
        }
        if (std::string_view(step.entry) == "gb_horizon_uint")
            require(std::ranges::find(pm4.air_data, 0x18181818u) != pm4.air_data.end(),
                    "narrow integer saturation word missing in AIR push data");
        if (std::string_view(step.entry) == "gb_path_tracer") {
            const uint32_t repeat = A8XX_TEX_SAMP_0_WRAP_S(A6XX_TEX_REPEAT) |
                                    A8XX_TEX_SAMP_0_WRAP_T(A6XX_TEX_REPEAT);
            const uint32_t linear = A8XX_TEX_SAMP_0_XY_MIN(A6XX_TEX_LINEAR) |
                                    A8XX_TEX_SAMP_0_XY_MAG(A6XX_TEX_LINEAR);
            require(std::ranges::any_of(pm4.samplers, [&](uint32_t sampler) {
                return (sampler & (linear | repeat)) == (linear | repeat);
            }), "inline Gen8 normalized repeat/linear sampler missing");
            require(std::ranges::any_of(pm4.samplers, [&](uint32_t sampler) {
                return (sampler & (linear | repeat)) == repeat;
            }), "integer inline sampler must use nearest filtering");
        }
    }
};

Bytes load(const char* path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    require(size > 0, "cannot open GB7.1 fixture metallib");
    Bytes bytes(static_cast<size_t>(size));
    file.seekg(0);
    require(bool(file.read(reinterpret_cast<char*>(bytes.data()), size)), "cannot read fixture metallib");
    return bytes;
}

void verify_mock(const Fixture& fixture, const char* path)
{
    const auto air = load(path);
    std::vector<Buffer> buffers;
    std::vector<Texture2D> textures;
    MockTrace trace{fixture, buffers, textures};
    auto engine = detail::make_mock_engine({
        .context = &trace,
        .complete = +[](void* context, const detail::MockDispatch& pm4) {
            static_cast<MockTrace*>(context)->observe(pm4);
        },
    });
    std::optional<Heap> heap;
    if (fixture.heap)
        heap = engine->allocate_heap(fixture.buffers.size() * heap_stride);
    for (size_t i = 0; i < fixture.buffers.size(); ++i) {
        const auto& buffer = fixture.buffers[i];
        const size_t offset = buffer.alias.value_or(i) * heap_stride;
        const auto allocated = heap ? heap->new_buffer(offset, buffer.size()) : engine->allocate(buffer.size());
        if (heap)
            require(allocated.gpu_address() > UINT32_MAX &&
                    allocated.gpu_address() == heap->gpu_address() + offset, "wrong 64-bit heap view address");
        std::ranges::copy(buffer.initial, allocated.contents().begin());
        buffers.push_back(allocated);
    }
    heap.reset();
    for (const auto& image : fixture.images)
        textures.push_back(engine->allocate_texture_2d(image.format, image.width, image.height));

    Engine::Batch batch;
    std::vector<uint32_t> default_particle;
    for (const auto& step : fixture.steps) {
        std::vector<uint32_t> spirv;
        const auto pipeline = engine->compile_air(air, step.entry, step.local, step.constants, &spirv);
        require(pipeline.binary_bytes() != 0 && pipeline.thread_execution_width() == 64,
                "no Wave64 Gen8 program");
        check_shader(step.entry, spirv);
        if (std::string_view(step.entry) == "gb_particle_physics") {
            if (step.constants.empty())
                default_particle = spirv;
            else
                require(default_particle != spirv, "Metal function constants did not specialize SPIR-V");
        }
        Engine::Batch::Dispatch dispatch{.pipeline = pipeline, .groups = step.groups,
                                         .threadgroup = step.shared};
        for (unsigned slot = 0; slot < step.buffers.size(); ++slot) {
            const int index = step.buffers[slot];
            if (index >= 0)
                dispatch.bindings.push_back({slot, buffers[index], 0, buffers[index].contents().size()});
        }
        for (unsigned slot = 0; slot < step.textures.size(); ++slot)
            dispatch.textures.push_back({slot, textures[step.textures[slot]]});
        batch.dispatches.push_back(std::move(dispatch));
    }
    const auto fence = engine->submit(batch);
    batch.dispatches.clear();
    require(fence && engine->queue_stats().submitted == 1 && trace.dispatched == 0,
            "expected one Gen8 Submit and a pending fence");
    require(engine->wait(fence) && engine->queue_stats().in_flight == 0 &&
            trace.dispatched == fixture.steps.size(), "Gen8 batch fence did not cover every dispatch");
}

MTLPixelFormat metal_format(PixelFormat format)
{
    switch (format) {
    case PixelFormat::r16_float: return MTLPixelFormatR16Float;
    case PixelFormat::r16_uint: return MTLPixelFormatR16Uint;
    case PixelFormat::rg16_float: return MTLPixelFormatRG16Float;
    case PixelFormat::rgba8_uint: return MTLPixelFormatRGBA8Uint;
    case PixelFormat::r32_float: return MTLPixelFormatR32Float;
    case PixelFormat::r32_uint: return MTLPixelFormatR32Uint;
    default: throw std::invalid_argument("unexpected fixture format");
    }
}

void verify_apple(const Fixture& fixture, const char* path)
{
    const auto device = MTLCreateSystemDefaultDevice();
    require(device != nil, "Apple Metal reference device unavailable");
    NSError* error = nil;
    const auto library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    if (!library)
        throw std::runtime_error(error.localizedDescription.UTF8String);

    constexpr MTLResourceOptions options = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked;
    id<MTLHeap> heap = nil;
    if (fixture.heap) {
        const auto desc = [[MTLHeapDescriptor alloc] init];
        desc.type = MTLHeapTypePlacement;
        desc.storageMode = MTLStorageModeShared;
        desc.hazardTrackingMode = MTLHazardTrackingModeTracked;
        desc.size = fixture.buffers.size() * heap_stride;
        heap = [device newHeapWithDescriptor:desc];
        require(heap != nil, "Apple shared placement heap unavailable");
    }

    const auto buffers = [[NSMutableArray<id<MTLBuffer>> alloc] init];
    for (size_t i = 0; i < fixture.buffers.size(); ++i) {
        const auto& input = fixture.buffers[i];
        id<MTLBuffer> buffer;
        if (input.alias)
            buffer = buffers[*input.alias];
        else if (heap)
            buffer = [heap newBufferWithLength:input.size() options:options offset:i * heap_stride];
        else
            buffer = [device newBufferWithLength:input.size() options:options];
        require(buffer != nil, "Apple reference buffer allocation failed");
        if (heap)
            require(buffer.heap == heap && buffer.heapOffset == input.alias.value_or(i) * heap_stride,
                    "wrong Apple heap placement");
        std::memset(buffer.contents, 0, input.size());
        if (!input.initial.empty())
            std::memcpy(buffer.contents, input.initial.data(), input.initial.size());
        [buffers addObject:buffer];
    }

    const auto textures = [[NSMutableArray<id<MTLTexture>> alloc] init];
    for (const auto& image : fixture.images) {
        const auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:metal_format(image.format)
                                                       width:image.width height:image.height mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = image.expected.empty() ? MTLTextureUsageShaderRead : MTLTextureUsageShaderWrite;
        const auto texture = [device newTextureWithDescriptor:desc];
        require(texture != nil, "Apple reference texture allocation failed");
        if (!image.initial.empty())
            [texture replaceRegion:MTLRegionMake2D(0, 0, image.width, image.height) mipmapLevel:0
                         withBytes:image.initial.data() bytesPerRow:image.row_bytes()];
        [textures addObject:texture];
    }

    const auto queue = [device newCommandQueue];
    const auto command = [queue commandBuffer];
    const auto encoder = [command computeCommandEncoder];
    require(encoder != nil, "Apple reference encoder unavailable");
    for (const auto& step : fixture.steps) {
        id<MTLFunction> function;
        if (std::string_view(step.entry) == "gb_particle_physics") {
            const auto constants = [[MTLFunctionConstantValues alloc] init];
            for (const auto& value : step.constants) {
                alignas(16) std::array<std::byte, 32> storage{};
                std::ranges::copy(value.bytes, storage.begin());
                if (value.name.empty())
                    [constants setConstantValue:storage.data() type:MTLDataType(value.metal_data_type)
                                       atIndex:value.index];
                else
                    [constants setConstantValue:storage.data() type:MTLDataType(value.metal_data_type)
                                      withName:@(value.name.data())];
            }
            function = [library newFunctionWithName:@(step.entry) constantValues:constants error:&error];
        } else {
            function = [library newFunctionWithName:@(step.entry)];
        }
        if (!function)
            throw std::runtime_error(error.localizedDescription.UTF8String ?: "Apple Metal function unavailable");
        const auto pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline)
            throw std::runtime_error(error.localizedDescription.UTF8String);
        [encoder setComputePipelineState:pipeline];
        if (step.dependency)
            [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
        for (unsigned slot = 0; slot < step.buffers.size(); ++slot) {
            const int index = step.buffers[slot];
            if (index >= 0)
                [encoder setBuffer:buffers[index] offset:0 atIndex:slot];
        }
        for (unsigned slot = 0; slot < step.textures.size(); ++slot)
            [encoder setTexture:textures[step.textures[slot]] atIndex:slot];
        for (const auto& memory : step.shared)
            [encoder setThreadgroupMemoryLength:memory.length atIndex:memory.index];
        const auto& g = step.groups;
        const auto& l = step.local;
        [encoder dispatchThreadgroups:MTLSizeMake(g[0], g[1], g[2])
                threadsPerThreadgroup:MTLSizeMake(l[0], l[1], l[2])];
    }
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted)
        throw std::runtime_error(command.error.localizedDescription.UTF8String ?: "Apple GPU dispatch failed");

    for (size_t i = 0; i < fixture.buffers.size(); ++i) {
        const auto& expected = fixture.buffers[i].expected;
        if (!expected.empty())
            require_equal({static_cast<const std::byte*>(buffers[i].contents), buffers[i].length},
                          expected, "Apple buffer");
    }
    for (size_t i = 0; i < fixture.images.size(); ++i) {
        const auto& image = fixture.images[i];
        if (image.expected.empty())
            continue;
        Bytes actual(image.expected.size());
        [textures[i] getBytes:actual.data() bytesPerRow:image.row_bytes()
                   fromRegion:MTLRegionMake2D(0, 0, image.width, image.height) mipmapLevel:0];
        require_equal(actual, image.expected, "Apple texture");
    }
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        try {
            require(argc == 4, "usage: gb71-tests mock|apple subtest metallib");
            const std::string_view mode = argv[1];
            const auto fixture = make_fixture(argv[2]);
            if (mode == "mock")
                verify_mock(fixture, argv[3]);
            else if (mode == "apple")
                verify_apple(fixture, argv[3]);
            else
                throw std::invalid_argument("unknown GB7.1 test backend");
            std::cout << argv[2] << " dispatches=" << fixture.steps.size()
                      << " result=" << (mode == "mock" ? "mock-pm4-and-fence" : "cpu-reference-match") << '\n';
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
}
