// SPDX-License-Identifier: MIT
// Int app fixture. Supply the selected Metal device and rt/intersector.metallib
// loaded on that same device. This file never selects or opens a device.
#import <Metal/Metal.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace {
struct Ray {
    float x, y, z = 1, near = .001f, dx = 0, dy = 0, dz = -1, far = 10;
    uint32_t mask = 255;
};
struct Hit {
    float t, u, v;
    uint32_t type, primitive, instance, user;
    float object[3];
};
static_assert(sizeof(Ray) == 36 && sizeof(Hit) == 40);
void check(bool ok, const char* what)
{
    if (!ok)
        throw std::runtime_error(what);
}
}

// Unit triangle vectors from direct-a830/rt/runner.cpp. A Metal descriptor
// assigns primitive zero. Only the type is defined on a miss.
void rayReadback(id<MTLDevice> device, id<MTLLibrary> library)
{
    printf("device=%s class=%s computeRT=%d renderRT=%d\n", device.name.UTF8String,
           NSStringFromClass([device class]).UTF8String, device.supportsRaytracing, device.supportsRaytracingFromRender);
    check(device.supportsRaytracing && library.device == device, "missing compute RT device or matching library");
    auto queue = [device newCommandQueue];
    constexpr auto shared = MTLResourceStorageModeShared;
    auto triangle = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    triangle.opaque = YES;
    triangle.vertexStride = 12;
    triangle.triangleCount = 1;
    auto mesh = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    mesh.usage = MTLAccelerationStructureUsageRefit;
    mesh.geometryDescriptors = @[triangle];
    MTLAccelerationStructureUserIDInstanceDescriptor instance{};
    for (int i = 0; i < 3; ++i)
        instance.transformationMatrix.columns[i].elements[i] = 1;
    instance.mask = 1;
    instance.userID = 17;
    auto scene = [MTLInstanceAccelerationStructureDescriptor descriptor];
    scene.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
    scene.instanceDescriptorStride = sizeof(instance);
    scene.instanceDescriptorBuffer = [device newBufferWithBytes:&instance length:sizeof(instance) options:shared];
    scene.instanceCount = 1;
    std::array<Ray, 64> rays;
    rays.fill(Ray{-5,-5});
    rays[0] = {.25f,.5f};
    rays[1] = {.75f,.75f};
    rays[2] = {-1,0};
    rays[3] = rays[0];
    rays[3].far = .5f;
    rays[4] = rays[0];
    rays[4].mask = 2;
    auto input = [device newBufferWithBytes:rays.data() length:sizeof(rays) options:shared];
    id<MTLAccelerationStructure> blas = nil, tlas = nil;
    for (int pass = 0; pass < 3; ++pass) {
        const float z = pass == 1 ? -1 : 0;
        const float vertices[] = {0,0,z, 1,0,z, 0,1,z};
        triangle.vertexBuffer = [device newBufferWithBytes:vertices length:sizeof(vertices) options:shared];
        if (!pass) {
            blas = [device newAccelerationStructureWithDescriptor:mesh];
            check(blas != nil, "BLAS allocation");
            scene.instancedAccelerationStructures = @[blas];
            tlas = [device newAccelerationStructureWithDescriptor:scene];
        }
        auto sizes = [device accelerationStructureSizesWithDescriptor:mesh];
        const NSUInteger bytes = pass == 1 ? sizes.refitScratchBufferSize : sizes.buildScratchBufferSize;
        auto top = [device accelerationStructureSizesWithDescriptor:scene];
        check(input && tlas && triangle.vertexBuffer && scene.instanceDescriptorBuffer && bytes && top.buildScratchBufferSize,
              "missing ray input, AS or scratch size");
        auto scratch = [device newBufferWithLength:bytes options:shared];
        auto temp = [device newBufferWithLength:top.buildScratchBufferSize options:shared];
        auto work = [queue commandBuffer];
        auto build = [work accelerationStructureCommandEncoder];
        check(build && scratch && temp, "AS encoder or scratch unavailable");
        if (pass == 1)
            [build refitAccelerationStructure:blas descriptor:mesh destination:nil scratchBuffer:scratch scratchBufferOffset:0];
        else
            [build buildAccelerationStructure:blas descriptor:mesh scratchBuffer:scratch scratchBufferOffset:0];
        [build buildAccelerationStructure:tlas descriptor:scene scratchBuffer:temp scratchBufferOffset:0];
        [build endEncoding];
        id<MTLBuffer> outputs[2];
        for (int level = 0; level < 2; ++level) {
            auto fn = [library newFunctionWithName:level ? @"trace_instanced" : @"trace_primitive"];
            NSError* error = nil;
            check(fn != nil, "missing intersector");
            auto pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
            check(pipeline != nil, error.localizedDescription.UTF8String ?: "ray pipeline");
            auto trace = [work computeCommandEncoder];
            auto output = [device newBufferWithLength:64*sizeof(Hit) options:shared];
            check(output.contents && trace, "ray output or encoder");
            std::memset(output.contents, 0xff, output.length);
            outputs[level] = output;
            [trace setComputePipelineState:pipeline];
            [trace setBuffer:input offset:0 atIndex:0];
            [trace setBuffer:output offset:0 atIndex:1];
            [trace setAccelerationStructure:level ? tlas : blas atBufferIndex:7];
            [trace dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [trace endEncoding];
            printf("pass=%d level=%d encoder=%s pipeline=%s\n", pass, level,
                   NSStringFromClass([trace class]).UTF8String, NSStringFromClass([pipeline class]).UTF8String);
        }
        auto completions = std::make_shared<std::atomic<unsigned>>(0);
        [work addCompletedHandler:^(id<MTLCommandBuffer>) { ++*completions; }];
        [work commit];
        [work waitUntilCompleted];
        check(work.status == MTLCommandBufferStatusCompleted && !work.error && *completions == 1, "ray completion");
        for (int level = 0; level < 2; ++level) {
            auto* hits = static_cast<const Hit*>(outputs[level].contents);
            printf("pass=%d level=%d completions=%u t=%g u=%g v=%g primitive=%u miss=%u masked=%u\n",
                   pass, level, completions->load(), hits[0].t, hits[0].u, hits[0].v,
                   hits[0].primitive, hits[1].type, hits[4].type);
            for (int i = 0; i < 64; ++i) {
                const Hit& h = hits[i];
                if (i && (level || i != 4))
                    check(h.type == 0, "unexpected hit or untouched output");
                else
                    check(h.type == 1 && h.primitive == 0 && std::abs(h.t-(1-z)) < .0001f &&
                          std::abs(h.u-.25f) < .0001f && std::abs(h.v-.5f) < .0001f &&
                          (!level || (h.instance == 0 && h.user == 17)), "incorrect ray hit");
            }
        }
    }
}
