/* SPDX-License-Identifier: MIT */
// Inserted into dawn/replay with the mock kernel connection: Metal's device list is the Direct bundle at DIRECT_BUNDLE, so
// that Dawn itself encodes the workload's copies for it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>

#include "DirectBundleHost.hpp"

@interface NSObject (AcceleratorPort)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static id<MTLDevice> direct()
{
    static id<MTLDevice> device;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const auto setup = reinterpret_cast<decltype(&dmHostSetup)>(dlsym(RTLD_DEFAULT, "dmHostSetup"));
        NSString* plugin = [@(getenv("DIRECT_BUNDLE") ?: "") stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
        if (!setup || !setup(DirectHostMode::native, 0, false) || !dlopen(plugin.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW)) {
            fprintf(stderr, "cannot open the bundle over the mock: %s\n", dlerror() ?: "no mock in this process");
            exit(2);
        }
        device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:hostService];
    });
    return device;
}
static NSArray<id<MTLDevice>>* copyAllDevices() NS_RETURNS_RETAINED { return @[ direct() ]; }
static id<MTLDevice> createSystemDefaultDevice() NS_RETURNS_RETAINED { return direct(); }

__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *with, *what; } interposed[] = {
    {reinterpret_cast<const void*>(copyAllDevices), reinterpret_cast<const void*>(MTLCopyAllDevices)},
    {reinterpret_cast<const void*>(createSystemDefaultDevice), reinterpret_cast<const void*>(MTLCreateSystemDefaultDevice)},
};
