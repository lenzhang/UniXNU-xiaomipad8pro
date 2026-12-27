/* SPDX-License-Identifier: MIT */
// Ordinary Metal as OpenGL, a Vulkan driver, bindless shaders and several threads use it, over the Direct plug-in.
//   gl_mixed --apple     this Mac's GPU draws gl_mixed.inc and has to give the expected pixels
//   gl_mixed BUNDLE      the plug-in records every part over the simulated kernel, and the recorded packets are checked
// direct-bundle-host runs the same parts as case dm-241 (test-bundle-host.sh BUNDLE BUILD OUT dm-241-gl-mixed), where
// the simulated kernel is the inserted phase3-iokit.dylib. No shader runs there: the oracle in gl_mixed_oracle.inc
// carries the script's geometry through the programmed scissor, viewport, depth, stencil and raster operation.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include "DirectBundleHost.hpp"
#include "transport.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <objc/message.h>
#include <objc/runtime.h>
#include <span>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

static void require(bool good, const char* what)
{
    if (!good)
        throw std::runtime_error(what);
}
template<class Fn> static Fn symbol(const char* name)
{
    void* address = dlsym(RTLD_DEFAULT, name);
    require(address != nullptr, name);
    return reinterpret_cast<Fn>(address);
}
#include "gl_mixed.inc"
#include "gl_mixed_oracle.inc"
#include "metal4_client.inc"
#include "compared_samplers.inc"
#include "parallel_encoders.inc"
#include "viewport_arrays.inc"
#include "local_imports.inc"

@interface NSObject (SlimCorePrincipal)
- (id)initWithAcceleratorPort:(unsigned)port;
@end

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0); // a crash keeps what was checked before it
    @autoreleasepool {
        try {
            if (argc == 2 && !strcmp(argv[1], "--apple")) {
                glMixed::measure(MTLCreateSystemDefaultDevice());
                return 0;
            }
            require(argc == 2, "usage: gl_mixed --apple | BUNDLE");
            require(symbol<decltype(&::dmHostSetup)>("dmHostSetup")(DirectHostMode::native, 0, false), "simulated kernel");
            NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
            require(dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW) != nullptr, "the plug-in does not load");
            id<MTLDevice> device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:hostService];
            require(device != nil, "no Direct device");
            unsigned failures = glMixed::replay(device);
            if (@available(macOS 26.0, *))
                failures += metal4Client::run(device);
            failures += comparedSamplers::run(device);
            failures += parallelEncoders::run(device);
            failures += viewportArrays::run(device);
            failures += localImports::run(device, getenv("PIANO_MIPMAP_METALLIB"));
            require(!failures, "gl_mixed");
            return 0;
        } catch (const std::exception& error) {
            fprintf(stderr, "FAIL %s\n", error.what());
            return 1;
        }
    }
}
