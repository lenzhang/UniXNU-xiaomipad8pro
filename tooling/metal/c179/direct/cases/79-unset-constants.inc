/* SPDX-License-Identifier: MIT */

namespace dm79Fixture {

constexpr char source[] = R"metal(
#include <metal_stdlib>
using namespace metal;

constant bool alternate [[function_constant(53)]];
constant uint amount [[function_constant(7)]];
constant uint overrideAmount [[function_constant(21)]];

kernel void dm79_route(device uint& ordinary [[buffer(0)]],
                       device uint& alternative [[buffer(1)]],
                       device uint& supplied [[buffer(2)]],
                       device uint& present [[buffer(3)]],
                       device uint& defaulted [[buffer(4)]])
{
    if (alternate)
        alternative = 1;
    else
        ordinary = 2;
    if (amount == 12u)
        supplied = 3;
    if (is_function_constant_defined(overrideAmount))
        present = 4;
    const uint effectiveAmount = is_function_constant_defined(overrideAmount) ? overrideAmount : 19u;
    if (effectiveAmount == 19u)
        defaulted = 5;
}
)metal";

constexpr uint32_t marker(unsigned slot) { return 0x79d00000u + slot; }

uint32_t dispatch(id<MTLDevice> device, id<MTLComputePipelineState> pipeline)
{
    static unsigned launches;
    static uint32_t bindings;
    launches = 0;
    bindings = 0;
    const auto command = [[device newCommandQueue] commandBuffer];
    const auto encoder = [command computeCommandEncoder];
    require(command && encoder, "create dm79 compute encoder");
    [encoder setComputePipelineState:pipeline];
    for (unsigned slot = 0; slot < 5; ++slot) {
        const uint32_t initial = marker(slot);
        const auto buffer = [device newBufferWithBytes:&initial length:sizeof(initial) options:shared];
        require(buffer, "allocate dm79 output binding");
        [encoder setBuffer:buffer offset:0 atIndex:slot];
    }
    const auto one = MTLSizeMake(1, 1, 1);
    [encoder dispatchThreadgroups:one threadsPerThreadgroup:one];
    [encoder endEncoding];

    // Read the actual buffer bindings decoded from PM4. The mock never writes
    // the shader's output, so the initial markers just identify the buffers.
    const auto observe = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    observe(+[](const detail::MockDispatch& dispatch) {
        ++launches;
        for (unsigned slot = 0; slot < dispatch.arguments.size(); ++slot) {
            const auto bytes = dispatch.arguments[slot].bytes;
            if (bytes.empty())
                continue;
            uint32_t initial = 0;
            require(bytes.size() == sizeof(initial), "unexpected dm79 binding size");
            std::memcpy(&initial, bytes.data(), sizeof(initial));
            require(initial == marker(slot), "dm79 binding references the wrong buffer");
            bindings |= 1u << slot;
        }
    });
    const auto before = readStats();
    [command commit];
    [command waitUntilCompleted];
    observe(nullptr);
    require(command.status == MTLCommandBufferStatusCompleted && !command.error,
            command.error.localizedDescription.UTF8String ?: "dm79 command did not complete");
    const auto after = readStats();
    require(launches == 1 && after.dispatches == before.dispatches + 1 &&
            after.compute == before.compute + 1 && after.retired == before.retired + 1,
            "dm79 expected one successful native dispatch");

    const auto trace = dm05Fixture::readTrace();
    const auto& attempt = dm05Fixture::findRecord(trace, after.compute, DMTraceKind::attempt);
    const auto& accepted = dm05Fixture::findRecord(trace, after.compute, DMTraceKind::acceptance);
    const auto& retired = dm05Fixture::findRecord(trace, after.compute, DMTraceKind::completion);
    require(attempt.meta.engine == unsigned(DirectHostOp::compute) && !attempt.payload.flags &&
            !attempt.payload.status && !accepted.payload.status && !retired.payload.status &&
            accepted.payload.parent == attempt.index + 1 && retired.payload.parent == accepted.index + 1 &&
            accepted.payload.fence && accepted.payload.fence == retired.payload.fence,
            "dm79 compute trace lost submit or retirement");
    return bindings;
}

} // namespace dm79Fixture

static void dm79(id<MTLDevice> device, char** argv)
{
    require(access(argv[2], R_OK) == 0 && access(argv[3], R_OK) == 0 && access(argv[4], R_OK) == 0,
            "dm79 needs the harness render, compute and generic metallib fixtures");
    NSError* error = nil;
    auto shaders = [device newLibraryWithSource:@(dm79Fixture::source) options:nil error:&error];
    require(shaders && !error, error.localizedDescription.UTF8String ?: "compile dm79 source");
    auto descriptor = [&](MTLFunctionConstantValues* values) {
        NSError* error = nil;
        auto fn = [shaders newFunctionWithName:@"dm79_route" constantValues:values error:&error];
        require(fn && !error, error.localizedDescription.UTF8String ?: "specialize dm79 function");
        auto desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = fn;
        return desc;
    };
    auto pipeline = [&](MTLComputePipelineDescriptor* desc, MTLPipelineOption options = MTLPipelineOptionNone) {
        NSError* error = nil;
        auto state = [device newComputePipelineStateWithDescriptor:desc options:options reflection:nil error:&error];
        require(state && !error, error.localizedDescription.UTF8String ?: "compile dm79 pipeline");
        return state;
    };

    const uint32_t amount = 12;
    const bool disabled = false, enabled = true;
    auto amountOnly = [MTLFunctionConstantValues new];
    [amountOnly setConstantValue:&amount type:MTLDataTypeUInt withName:@"amount"];
    require(![shaders newFunctionWithName:@"dm79_missing" constantValues:amountOnly error:&error] &&
            [error.domain isEqualToString:MTLLibraryErrorDomain],
            "dm79 absent entry must fail at specialization");
    auto wrongType = [MTLFunctionConstantValues new];
    [wrongType setConstantValue:&amount type:MTLDataTypeUInt withName:@"amount"];
    [wrongType setConstantValue:&amount type:MTLDataTypeUInt atIndex:53];
    error = nil;
    require(![device newComputePipelineStateWithDescriptor:descriptor(wrongType)
                options:MTLPipelineOptionNone reflection:nil error:&error] &&
            [error.domain isEqualToString:MTLLibraryErrorDomain] &&
            [error.localizedDescription containsString:@"FunctionConstantType"],
            "dm79 wrong constant type must fail at pipeline compilation");
    require(!readStats().compute && dm05Fixture::readTrace().empty(),
            "dm79 invalid specialization reached the command transport");

    MTLFunctionConstantValues* explicitFalse = [amountOnly copy];
    [explicitFalse setConstantValue:&disabled type:MTLDataTypeBool atIndex:53];
    MTLFunctionConstantValues* forward = [amountOnly copy];
    [forward setConstantValue:&enabled type:MTLDataTypeBool withName:@"alternate"];
    auto reverse = [MTLFunctionConstantValues new];
    [reverse setConstantValue:&enabled type:MTLDataTypeBool withName:@"alternate"];
    [reverse setConstantValue:&amount type:MTLDataTypeUInt withName:@"amount"];

    auto first = descriptor(forward);
    auto truePipeline = pipeline(first);
    error = nil;
    auto archive = [device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&error];
    require(archive && !error, error.localizedDescription.UTF8String ?: "create dm79 pipeline archive");
    require([archive addComputePipelineFunctionsWithDescriptor:first error:&error],
            error.localizedDescription.UTF8String ?: "archive dm79 pipeline identity");
    auto reordered = descriptor(reverse);
    reordered.binaryArchives = @[archive];
    auto reorderedPipeline = pipeline(reordered, MTLPipelineOptionFailOnBinaryArchiveMiss);

    constexpr uint32_t falseBindings = (1u << 0) | (1u << 2) | (1u << 4);
    constexpr uint32_t trueBindings = (1u << 1) | (1u << 2) | (1u << 4);
    require(dm79Fixture::dispatch(device, pipeline(descriptor(explicitFalse))) == falseBindings,
            "dm79 explicit false must bind the ordinary, named value and default outputs");
    require(dm79Fixture::dispatch(device, truePipeline) == trueBindings &&
            dm79Fixture::dispatch(device, reorderedPipeline) == trueBindings,
            "dm79 equivalent true specializations must bind the alternative, named value and default outputs");
    puts("dm79 explicit false and true bindings passed, including reordered archive reuse");

    const auto omittedBindings = dm79Fixture::dispatch(device, pipeline(descriptor(amountOnly)));
    printf("dm79 omitted bool active bindings mask 0x%x, expected 0x%x\n", omittedBindings, falseBindings);
    require(omittedBindings == falseBindings,
            "dm79 retry must retain the named value and default while optional presence stays false");
}
