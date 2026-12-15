/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +real +stub

namespace dm08Fixture {

// The sink kernel writes one marker word per bound buffer. The sampler kernel
// only needs the texture and sampler arguments to occupy their descriptor
// slots; the mock never executes shader ISA.
constexpr char source[] = R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void dm08_sink(device uint* first [[buffer(0)]],
                      device uint* second [[buffer(1)]],
                      device uint* third [[buffer(2)]])
{
    first[0] = 0x08d000a1u;
    second[0] = 0x08d000a2u;
    third[0] = 0x08d000a3u;
}
kernel void dm08_sample(texture2d<float> sampled [[texture(0)]],
                        sampler filtered [[sampler(0)]],
                        device uint* result [[buffer(0)]])
{
    result[0] = uint(sampled.sample(filtered, float2(0.5)).r * 255.0);
}
)metal";

constexpr uint32_t markerFirst = 0x08d000a1u, markerSecond = 0x08d000a2u,
                   markerThird = 0x08d000a3u, markerOffset = 0x08d000b4u;

struct Launch {
    std::vector<std::vector<std::byte>> buffers;
    std::vector<uint32_t> samplers;
};

std::vector<Launch> launches;

void capture(const detail::MockDispatch& dispatch)
{
    Launch launch;
    for (const auto& argument : dispatch.arguments)
        if (!argument.bytes.empty())
            launch.buffers.emplace_back(argument.bytes.begin(), argument.bytes.end());
    launch.samplers = dispatch.samplers;
    launches.push_back(std::move(launch));
}

uint32_t firstWord(const std::vector<std::byte>& bytes)
{
    require(bytes.size() >= sizeof(uint32_t), "dm08 binding lost its marker word");
    uint32_t word = 0;
    std::memcpy(&word, bytes.data(), sizeof(word));
    return word;
}

id<MTLComputePipelineState> pipelineFor(id<MTLDevice> device, id<MTLLibrary> lib, const char* entry)
{
    NSError* error = nil;
    auto function = [lib newFunctionWithName:@(entry)];
    require(function != nil, "dm08 kernel entry missing");
    auto pipeline = [device newComputePipelineStateWithFunction:function error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "compile dm08 pipeline");
    return pipeline;
}

// One command buffer is one submission and one fence retirement; every
// dispatch inside it retires separately.
void requireRetired(const DirectHostStats& before, unsigned submits, unsigned dispatches,
                    unsigned retirements, const char* part)
{
    const auto after = readStats();
    require(after.dispatches == before.dispatches + dispatches &&
            after.compute == before.compute + submits &&
            after.retired == before.retired + retirements, part);
}

// Declared buffers whose last local references die before commit: the
// snapshot's retainResource must keep every reachable root alive.
void declaredDispatch(id<MTLDevice> device, id<MTLComputePipelineState> pipeline)
{
    const auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    observe(+[](const detail::MockDispatch& dispatch) { dm08Fixture::capture(dispatch); });
    launches.clear();
    const auto before = readStats();
    auto command = [[device newCommandQueue] commandBuffer];
    {
        auto encoder = [command computeCommandEncoder];
        require(encoder != nil, "create dm08 compute encoder");
        [encoder setComputePipelineState:pipeline];
        for (unsigned slot = 0; slot < 3; ++slot) {
            const uint32_t marker = slot == 0 ? markerFirst : slot == 1 ? markerSecond : markerThird;
            auto buffer = [device newBufferWithBytes:&marker length:sizeof(marker) options:shared];
            require(buffer != nil, "allocate dm08 declared buffer");
            [encoder setBuffer:buffer offset:0 atIndex:slot];
            [encoder useResource:buffer usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        }
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    }
    [command commit];
    [command waitUntilCompleted];
    observe(nullptr);
    require(command.status == MTLCommandBufferStatusCompleted && !command.error,
            command.error.localizedDescription.UTF8String ?: "dm08 declared dispatch did not complete");
    require(launches.size() == 1 && launches[0].buffers.size() == 3 &&
            firstWord(launches[0].buffers[0]) == markerFirst &&
            firstWord(launches[0].buffers[1]) == markerSecond &&
            firstWord(launches[0].buffers[2]) == markerThird,
            "dm08 declared bindings reference the wrong buffer or went stale");
    requireRetired(before, 1, 1, 1, "dm08 declared dispatch did not retire once");

    const auto trace = dm05Fixture::readTrace();
    const auto& attempt = dm05Fixture::findRecord(trace, readStats().compute, DMTraceKind::attempt);
    const auto& accepted = dm05Fixture::findRecord(trace, readStats().compute, DMTraceKind::acceptance);
    const auto& retired = dm05Fixture::findRecord(trace, readStats().compute, DMTraceKind::completion);
    require(attempt.meta.engine == unsigned(DirectHostOp::compute) && !attempt.payload.flags &&
            !attempt.payload.status && !accepted.payload.status && !retired.payload.status &&
            accepted.payload.parent == attempt.index + 1 && retired.payload.parent == accepted.index + 1 &&
            accepted.payload.fence && accepted.payload.fence == retired.payload.fence,
            "dm08 compute trace lost submit or retirement; the descriptor-table gates "
            "(zero sentinel and slot checks) must accept the table for this record");
}

// Three identical dispatches; the middle one moves buffer 0's offset only.
void offsetUpdateDispatches(id<MTLDevice> device, id<MTLComputePipelineState> pipeline)
{
    const auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    observe(+[](const detail::MockDispatch& dispatch) { dm08Fixture::capture(dispatch); });
    launches.clear();
    const auto before = readStats();
    std::array<uint32_t, 16> head{};
    head[0] = markerFirst;
    head[4] = markerOffset; // Byte offset 16.
    auto first = [device newBufferWithBytes:head.data() length:head.size() * sizeof(uint32_t) options:shared];
    const uint32_t second = markerSecond, third = markerThird;
    auto secondBuffer = [device newBufferWithBytes:&second length:sizeof(second) options:shared];
    auto thirdBuffer = [device newBufferWithBytes:&third length:sizeof(third) options:shared];
    require(first && secondBuffer && thirdBuffer, "allocate dm08 offset-update buffers");
    auto command = [[device newCommandQueue] commandBuffer];
    {
        auto encoder = [command computeCommandEncoder];
        require(encoder != nil, "create dm08 offset-update encoder");
        const auto one = MTLSizeMake(1, 1, 1);
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:first offset:0 atIndex:0];
        [encoder setBuffer:secondBuffer offset:0 atIndex:1];
        [encoder setBuffer:thirdBuffer offset:0 atIndex:2];
        [encoder useResource:first usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        [encoder setBuffer:first offset:16 atIndex:0];
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        [encoder setBuffer:first offset:0 atIndex:0];
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        [encoder endEncoding];
    }
    [command commit];
    [command waitUntilCompleted];
    observe(nullptr);
    require(command.status == MTLCommandBufferStatusCompleted && !command.error,
            command.error.localizedDescription.UTF8String ?: "dm08 offset-update command did not complete");
    require(launches.size() == 3, "dm08 expected three launches from one encoder");
    unsigned moved = 0;
    for (const auto& launch : launches) {
        require(launch.buffers.size() == 3, "dm08 offset-update lost a sibling binding");
        if (firstWord(launch.buffers[0]) == markerOffset) {
            // The moved range is 64 - 16 = 48 bytes.
            require(launch.buffers[0].size() == 48, "dm08 offset update bound the wrong extent");
            ++moved;
        } else {
            require(launch.buffers[0].size() == 64 && firstWord(launch.buffers[0]) == markerFirst,
                    "dm08 offset-only update kept a stale binding");
        }
        require(firstWord(launch.buffers[1]) == markerSecond && firstWord(launch.buffers[2]) == markerThird,
                "dm08 offset update disturbed a sibling binding");
    }
    require(moved == 1, "dm08 offset-only update did not reach exactly one launch");
    requireRetired(before, 1, 3, 1, "dm08 offset-update dispatches did not retire");
}

// The same pipeline dispatches twice with a different sampler state between.
void samplerRebind(id<MTLDevice> device, id<MTLLibrary> lib)
{
    const auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    observe(+[](const detail::MockDispatch& dispatch) { dm08Fixture::capture(dispatch); });
    launches.clear();
    const auto before = readStats();
    auto textureDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                               width:4 height:4 mipmapped:NO];
    auto texture = [device newTextureWithDescriptor:textureDescriptor];
    require(texture != nil, "create dm08 sample texture");
    const auto pipeline = pipelineFor(device, lib, "dm08_sample");
    auto command = [[device newCommandQueue] commandBuffer];
    {
        auto encoder = [command computeCommandEncoder];
        require(encoder != nil, "create dm08 sampler encoder");
        auto result = [device newBufferWithLength:16 options:shared];
        require(result != nil, "allocate dm08 sampler result");
        [encoder setComputePipelineState:pipeline];
        [encoder setTexture:texture atIndex:0];
        [encoder setBuffer:result offset:0 atIndex:0];
        [encoder useResource:texture usage:MTLResourceUsageRead];
        auto nearest = [MTLSamplerDescriptor new];
        nearest.minFilter = MTLSamplerMinMagFilterNearest;
        nearest.magFilter = MTLSamplerMinMagFilterNearest;
        nearest.sAddressMode = MTLSamplerAddressModeClampToEdge;
        auto linear = [MTLSamplerDescriptor new];
        linear.minFilter = MTLSamplerMinMagFilterLinear;
        linear.magFilter = MTLSamplerMinMagFilterLinear;
        linear.sAddressMode = MTLSamplerAddressModeRepeat;
        linear.lodMinClamp = 0.25f;
        linear.lodMaxClamp = 3.0f;
        const auto one = MTLSizeMake(1, 1, 1);
        [encoder setSamplerState:[device newSamplerStateWithDescriptor:nearest] atIndex:0];
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        [encoder setSamplerState:[device newSamplerStateWithDescriptor:linear] atIndex:0];
        [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
        [encoder endEncoding];
    }
    [command commit];
    [command waitUntilCompleted];
    observe(nullptr);
    require(command.status == MTLCommandBufferStatusCompleted && !command.error,
            command.error.localizedDescription.UTF8String ?: "dm08 sampler rebind did not complete");
    require(launches.size() == 2, "dm08 sampler rebind expected two launches");
    require(!launches[0].samplers.empty() && !launches[1].samplers.empty() &&
            launches[0].samplers != launches[1].samplers,
            "dm08 sampler rebind kept a stale sampler word");
    requireRetired(before, 1, 2, 1, "dm08 sampler rebind dispatches did not retire");
}

// The shipped generic compute fixture still retires through the same sink.
void genericFixture(id<MTLDevice> device, const char* path)
{
    const auto generic = library(device, path);
    const auto pipeline = pipelineFor(device, generic, "generic_private");
    const auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    observe(+[](const detail::MockDispatch& dispatch) { dm08Fixture::capture(dispatch); });
    launches.clear();
    const auto before = readStats();
    auto command = [[device newCommandQueue] commandBuffer];
    {
        auto encoder = [command computeCommandEncoder];
        require(encoder != nil, "create dm08 fixture encoder");
        auto bytes = [device newBufferWithLength:256 options:shared];
        require(bytes != nil, "allocate dm08 fixture buffer");
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:bytes offset:0 atIndex:0];
        [encoder useResource:bytes usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    }
    [command commit];
    [command waitUntilCompleted];
    observe(nullptr);
    require(command.status == MTLCommandBufferStatusCompleted && !command.error,
            command.error.localizedDescription.UTF8String ?: "dm08 generic fixture did not complete");
    require(launches.size() == 1, "dm08 generic fixture expected one launch");
    requireRetired(before, 1, 1, 1, "dm08 generic fixture did not retire");
}

void hold(id<MTLDevice> device)
{
    NSError* error = nil;
    auto lib = [device newLibraryWithSource:@(source) options:nil error:&error];
    require(lib != nil, error.localizedDescription.UTF8String ?: "compile dm08 hold source");
    const auto pipeline = pipelineFor(device, lib, "dm08_sink");
    const uint32_t marker = markerFirst;
    auto buffer = [device newBufferWithBytes:&marker length:sizeof(marker) options:shared];
    require(buffer != nil, "allocate dm08 hold buffer");
    auto command = [[device newCommandQueue] commandBuffer];
    {
        auto encoder = [command computeCommandEncoder];
        require(encoder != nil, "create dm08 hold encoder");
        [encoder setComputePipelineState:pipeline];
        // The sink reads and writes all three slots; the engine refuses a slot
        // the shader uses but leaves unbound. Park the fence on one submit with
        // every used slot bound (the mock never executes the ISA).
        [encoder setBuffer:buffer offset:0 atIndex:0];
        [encoder setBuffer:buffer offset:0 atIndex:1];
        [encoder setBuffer:buffer offset:0 atIndex:2];
        [encoder useResource:buffer usage:MTLResourceUsageWrite];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    }
    const auto before = readStats();
    [command commit];
    const auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
    const auto release = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
    require(waiting() && command.status != MTLCommandBufferStatusCompleted &&
            readStats().retired == before.retired,
            "hold mode did not park the first compute fence before release");
    release();
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusCompleted && !command.error &&
            readStats().retired == before.retired + 1 &&
            readStats().dispatches == before.dispatches + 1 &&
            readStats().compute == before.compute + 1,
            "hold mode compute did not retire exactly once after release");
    puts("dm08 held the first compute fence and retired after release");
}

void descriptorSink(id<MTLDevice> device, const char* genericPath)
{
    NSError* error = nil;
    auto lib = [device newLibraryWithSource:@(source) options:nil error:&error];
    require(lib != nil, error.localizedDescription.UTF8String ?: "compile dm08 source");
    const auto pipeline = pipelineFor(device, lib, "dm08_sink");
    declaredDispatch(device, pipeline);
    offsetUpdateDispatches(device, pipeline);
    samplerRebind(device, lib);
    genericFixture(device, genericPath);
    puts("dm08 declared roots, offset-only updates, sampler rebind and the generic fixture passed");
}

} // namespace dm08Fixture

static void dm11(id<MTLDevice> device, char** argv)
{
    require(access(argv[2], R_OK) == 0 && access(argv[3], R_OK) == 0 && access(argv[4], R_OK) == 0,
            "dm08 needs the harness render, compute and generic metallib fixtures");
    const std::string_view name = argv[5];
    if (name.ends_with("+hold"))
        withinTwoSeconds(^{ dm08Fixture::hold(device); });
    else
        dm08Fixture::descriptorSink(device, argv[4]);
}