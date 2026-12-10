// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the actual NAM entry point with either a native A830 or its IOKit host peer.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include "NativeAdrenoABI.h"

using Open = id (*)(const char *, const char *, uint64_t, void (*)(const char *, const char *));
using MethodCalls = unsigned (*)(uint32_t);
using Discard = void (*)();

static constexpr NSUInteger block = 4 << 20;
static constexpr NSUInteger row = 256;

static bool transition(NSArray *resources, MTLPurgeableState state,
                       MTLPurgeableState expected) {
    for (id<MTLResource> resource in resources) {
        const MTLPurgeableState previous = [resource setPurgeableState:state];
        if (previous != expected) {
            fprintf(stderr, "%s state %lu: previous=%lu expected=%lu\n",
                    resource.label.UTF8String, (unsigned long)state, (unsigned long)previous,
                    (unsigned long)expected);
            return false;
        }
    }
    return true;
}

static id<MTLCommandBuffer> encode(id<MTLCommandQueue> queue, id<MTLTexture> texture,
                                   id<MTLBuffer> buffer, id<MTLBuffer> heapBuffer,
                                   id<MTLBuffer> result) {
    id<MTLCommandBuffer> command = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    id<MTLRenderCommandEncoder> render = [command renderCommandEncoderWithDescriptor:pass];
    if (!render) return nil;
    [render endEncoding];

    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    if (!blit) return nil;
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0
              sourceOrigin:MTLOriginMake(960, 1023, 0) sourceSize:MTLSizeMake(64, 1, 1)
                 toBuffer:result destinationOffset:0 destinationBytesPerRow:row
  destinationBytesPerImage:row];
    NSUInteger offset = row;
    for (id<MTLBuffer> source in @[buffer, heapBuffer]) {
        [blit fillBuffer:source range:NSMakeRange(block - row, row) value:0x5a];
        [blit copyFromBuffer:source sourceOffset:block - row toBuffer:result
           destinationOffset:offset size:row];
        offset += row;
    }
    [blit endEncoding];
    return command;
}

static bool finish(id<MTLCommandBuffer> command, id<MTLBuffer> result, bool host) {
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "command status=%lu error=%s\n", (unsigned long)command.status,
                command.error.localizedDescription.UTF8String ?: "none");
        return false;
    }
    if (host) return true;
    const uint8_t *bytes = static_cast<const uint8_t *>(result.contents);
    for (NSUInteger i = 0; i < row; i += 4) {
        if (bytes[i] || bytes[i + 1] || bytes[i + 2] != 255 || bytes[i + 3] != 255)
            return false;
    }
    for (NSUInteger i = row; i < row * 3; ++i) {
        if (bytes[i] != 0x5a) return false;
    }
    return true;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 4 && (argc != 5 || strcmp(argv[4], "--hostsim") != 0)) {
            fprintf(stderr, "usage: purgeability-probe NAM TURNIP CACHE [--hostsim]\n");
            return 2;
        }
        void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        auto open = reinterpret_cast<Open>(plugin ? dlsym(plugin, "native_bridge_metal_open") : nullptr);
        if (!open) { fprintf(stderr, "could not load NAM: %s\n", dlerror()); return 1; }
        auto calls = reinterpret_cast<MethodCalls>(dlsym(RTLD_DEFAULT, "host_gpu_calls"));
        auto discard = reinterpret_cast<Discard>(dlsym(RTLD_DEFAULT, "host_gpu_discard_volatile"));
        const bool host = argc == 5;
        if (host && (!calls || !discard)) { fprintf(stderr, "missing A830 host peer\n"); return 1; }
        id<MTLDevice> device = open(argv[2], argv[3], 0x4e41, nullptr);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> buffer = [device newBufferWithLength:block options:MTLResourceStorageModePrivate];
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1024 height:1024 mipmapped:NO];
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
        MTLSizeAndAlign requirements = [device heapBufferSizeAndAlignWithLength:block options:MTLResourceStorageModePrivate];
        MTLHeapDescriptor *heapDescriptor = [MTLHeapDescriptor new];
        heapDescriptor.storageMode = MTLStorageModePrivate;
        heapDescriptor.size = requirements.size;
        id<MTLHeap> heap = [device newHeapWithDescriptor:heapDescriptor];
        id<MTLBuffer> heapBuffer = [heap newBufferWithLength:block options:MTLResourceStorageModePrivate];
        id<MTLBuffer> result = [device newBufferWithLength:row * 3 options:MTLResourceStorageModeShared];
        if (!queue || !buffer || !texture || !heapBuffer || !result) {
            fprintf(stderr, "could not allocate Metal probe resources\n");
            return 1;
        }
        buffer.label = @"buffer";
        texture.label = @"texture";
        heap.label = @"heap";
        NSArray *resources = @[buffer, texture, heap];

        // Keep each reference in an encoded command across the state change. In host simulation
        // the reclaim pass and actual wire calls are observable, but the peer executes no shaders.
        const MTLPurgeableState states[] = {MTLPurgeableStateVolatile, MTLPurgeableStateEmpty,
                                          MTLPurgeableStateNonVolatile};
        for (auto state : states) {
            id<MTLCommandBuffer> command = encode(queue, texture, buffer, heapBuffer, result);
            if (!command) { fprintf(stderr, "could not encode Metal work\n"); return 1; }
            const MTLPurgeableState previous = state == MTLPurgeableStateVolatile ? MTLPurgeableStateNonVolatile
                : state == MTLPurgeableStateEmpty ? MTLPurgeableStateVolatile : MTLPurgeableStateEmpty;
            const unsigned before = host ? calls(NativeAdrenoMethodBoSetPurgeable) : 0;
            if (!transition(resources, state, previous)) return 1;
            if (host && calls(NativeAdrenoMethodBoSetPurgeable) != before) {
                fprintf(stderr, "live resource reached BoSetPurgeable\n");
                return 1;
            }
            if (host && state == MTLPurgeableStateVolatile) discard();
            if (!transition(resources, MTLPurgeableStateKeepCurrent, state)) return 1;
            if (host && calls(NativeAdrenoMethodBoSetPurgeable) != before) {
                fprintf(stderr, "live resource queried BoSetPurgeable\n");
                return 1;
            }
            if (!finish(command, result, host)) {
                fprintf(stderr, "tail readback or completion failed in state %lu\n", (unsigned long)state);
                return 1;
            }
        }
        printf("PASS: 4 MiB buffer, texture and heap survived Volatile, Empty and NonVolatile submissions (%s)\n",
               host ? "A830 host peer, wire calls checked" : "A830 GPU, readback checked");
        return 0;
    }
}
