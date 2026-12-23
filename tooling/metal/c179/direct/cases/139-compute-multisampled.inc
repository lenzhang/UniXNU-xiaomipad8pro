/* SPDX-License-Identifier: MIT */

// Conformance D05 (Dawn NonzeroMultisampledTextureCreationTests.TextureCreationClears, TextureShaderBuiltinTests,
// Multisampled{Interpolation,Sampling}Test.SamplePositions: "unsupported Direct compute image", 12 rows): a compute
// kernel reads a multisampled texture bound to a texture slot, and one resident through an argument buffer. Both
// bind their packed descriptors (the layout carries the sample count); a 2D array and a 3D storage texture in the
// same argument buffer bind beside them.

namespace dm139Fixture {

constexpr const char* kMsl = R"metal(
#include <metal_stdlib>
using namespace metal;

kernel void dm139_direct(texture2d_ms<float> samples [[texture(0)]], device float4* out [[buffer(0)]],
                         uint tid [[thread_position_in_grid]])
{
    out[tid] = samples.read(uint2(tid, 0), tid & 3);
}

struct Resources {
    texture2d_ms<float> samples [[id(0)]];
    texture2d_array<float> layers [[id(1)]];
    texture3d<float, access::read_write> volume [[id(2)]];
};

kernel void dm139_arguments(constant Resources& args [[buffer(0)]], device float4* out [[buffer(1)]],
                            uint tid [[thread_position_in_grid]])
{
    out[tid] = args.samples.read(uint2(tid, 0), 1) + args.layers.read(uint2(tid, 0), 1);
    args.volume.write(float4(float(tid)), uint3(tid, 0, 1));
}
)metal";

} // namespace dm139Fixture

static void dm139(id<MTLDevice> device, char** argv)
{
    (void)argv;
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(dm139Fixture::kMsl) options:nil error:&error];
    require(lib != nil && error == nil, error ? error.localizedDescription.UTF8String : "dm139 library");
    id<MTLComputePipelineState> direct =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"dm139_direct"] error:&error];
    require(direct != nil, error ? error.localizedDescription.UTF8String : "dm139 direct pipeline");
    id<MTLFunction> argumentsFunction = [lib newFunctionWithName:@"dm139_arguments"];
    id<MTLComputePipelineState> arguments =
        [device newComputePipelineStateWithFunction:argumentsFunction error:&error];
    require(arguments != nil, error ? error.localizedDescription.UTF8String : "dm139 argument pipeline");

    auto make = [&](MTLTextureType type, MTLTextureUsage usage, NSUInteger samples, NSUInteger depth,
                    NSUInteger layers) {
        auto* d = [MTLTextureDescriptor new];
        d.textureType = type;
        d.pixelFormat = MTLPixelFormatRGBA16Float;
        d.width = 8;
        d.height = 4;
        d.depth = depth;
        d.arrayLength = layers;
        d.sampleCount = samples;
        d.storageMode = MTLStorageModePrivate;
        d.usage = usage;
        id<MTLTexture> texture = [device newTextureWithDescriptor:d];
        require(texture != nil, "dm139 texture");
        return texture;
    };
    id<MTLTexture> ms = make(MTLTextureType2DMultisample, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 4, 1, 1);
    id<MTLTexture> layers = make(MTLTextureType2DArray, MTLTextureUsageShaderRead, 1, 1, 3);
    id<MTLTexture> volume = make(MTLTextureType3D, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 2, 1);
    id<MTLBuffer> out = [device newBufferWithLength:8 * 16 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];

    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
        [encoder setComputePipelineState:direct];
        [encoder setTexture:ms atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [encoder endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        printf("dm139 direct: status=%ld %s\n", long(cb.status),
               cb.error ? cb.error.localizedDescription.UTF8String : "");
        require(cb.status == MTLCommandBufferStatusCompleted, "dm139 a multisampled texture in a compute slot");
    }
    {
        id<MTLArgumentEncoder> argumentEncoder = [argumentsFunction newArgumentEncoderWithBufferIndex:0];
        require(argumentEncoder != nil, "dm139 argument encoder");
        id<MTLBuffer> table = [device newBufferWithLength:argumentEncoder.encodedLength
                                                  options:MTLResourceStorageModeShared];
        [argumentEncoder setArgumentBuffer:table offset:0];
        [argumentEncoder setTexture:ms atIndex:0];
        [argumentEncoder setTexture:layers atIndex:1];
        [argumentEncoder setTexture:volume atIndex:2];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
        [encoder setComputePipelineState:arguments];
        [encoder setBuffer:table offset:0 atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:1];
        [encoder useResource:ms usage:MTLResourceUsageRead];
        [encoder useResource:layers usage:MTLResourceUsageRead];
        [encoder useResource:volume usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [encoder dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [encoder endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        printf("dm139 arguments: status=%ld %s\n", long(cb.status),
               cb.error ? cb.error.localizedDescription.UTF8String : "");
        require(cb.status == MTLCommandBufferStatusCompleted,
                "dm139 multisampled, 2D array and 3D storage textures in an argument buffer");
    }
    puts("dm139 compute multisampled passed");
}
