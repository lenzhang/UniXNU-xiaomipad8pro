/* SPDX-License-Identifier: MIT */
// Mac Catalyst (PLATFORM_MACCATALYST = 6, _CFMZEnabled() = 1) host registration
// regression test for NativeAdrenoMetal.bundle.
//
// Weather runs as Mac Catalyst (platform 6), causing Apple's MTLAddDevice() to
// invoke -[_MTLDevice allowLibrariesFromOtherPlatforms] on the plugin's
// NAMDirectDevice. Without -[_MTLDevice init] having initialized
// _MTLDevice._libraryBuilder (+0x1d8), that writes zero to [NULL + 0x28]
// (EXC_BAD_ACCESS / SIGSEGV at 0x28).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <cstdio>
#include <stdexcept>

#include "DirectBundleHost.hpp"

extern "C" uint32_t dyld_get_active_platform(void);
extern "C" int _CFMZEnabled(void);

@interface NSObject (NAMCatalystHost)
- (id)initWithAcceleratorPort:(unsigned)port;
- (void)unloadShaderCaches;
@end

namespace {

void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void checkForeignLibraries(id<MTLDevice> device, NSURL* thinURL, NSURL* universalURL)
{
    NSError* error = nil;
    NSData* bytes = [NSData dataWithContentsOfURL:thinURL options:0 error:&error];
    require(bytes.length > 0, "read iOS dynamic Metal library fixture");
    dispatch_data_t data = dispatch_data_create(bytes.bytes, bytes.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSString* installName = @"@rpath/CatalystForeign.metallib";
    id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
    require(library.device == device && library.type == MTLLibraryTypeDynamic &&
            [library.installName isEqualToString:installName] && !error,
            error.localizedDescription.UTF8String ?: "load iOS library from data");

    id<MTLDynamicLibrary> dynamic = [device newDynamicLibrary:library error:&error];
    require(dynamic.device == device && [dynamic.installName isEqualToString:installName] && !error,
            error.localizedDescription.UTF8String ?: "create dynamic library from iOS library");

    for (NSURL* url in @[thinURL, universalURL]) {
        dynamic = [device newDynamicLibraryWithURL:url error:&error];
        require(dynamic.device == device && [dynamic.installName isEqualToString:installName] && !error,
                error.localizedDescription.UTF8String ?: "load thin or universal iOS dynamic library by URL");
    }
    auto* descriptor = [MTLBinaryArchiveDescriptor new];
    descriptor.url = thinURL;
    id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
    require(archive == nil && error.localizedDescription.length > 0,
            "iOS dynamic library used as a binary archive must return an archive NSError");
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        try {
            if (argc != 4) {
                std::fprintf(stderr, "usage: %s BUNDLE_PATH THIN_IOS_METALLIB UNIVERSAL_IOS_METALLIB\n", argv[0]);
                return 2;
            }
            const uint32_t platform = dyld_get_active_platform();
            const int mzEnabled = _CFMZEnabled();
            require(platform == 6u, "catalyst-mtldevice must execute as PLATFORM_MACCATALYST (6)");
            require(mzEnabled != 0, "catalyst-mtldevice requires _CFMZEnabled() != 0");

            auto setup = reinterpret_cast<decltype(&piano_phase3_host_setup)>(
                dlsym(RTLD_DEFAULT, "piano_phase3_host_setup"));
            require(setup != nullptr, "missing piano_phase3_host_setup interposer");
            setup(DirectHostMode::native);

            NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
            void* plugin = dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW);
            require(plugin != nullptr, plugin ? "" : dlerror());

            Class principal = NSClassFromString(@"NativeAdrenoMetalDevice");
            require(principal != Nil, "bundle principal class NativeAdrenoMetalDevice missing");
            id<MTLDevice> device = [[principal alloc] initWithAcceleratorPort:hostService];
            require(device != nil, "initWithAcceleratorPort: returned nil");

            Class base = objc_getClass("_MTLDevice");
            Class cls = object_getClass(device);
            require(base && class_getSuperclass(cls) == base,
                    "catalyst-mtldevice requires real _MTLDevice superclass");

            // Initialize Metal's device array via MTLCopyAllDevices(), then
            // register the plugin device through Apple's real MTLAddDevice().
            // Because _CFMZEnabled() is 1 in this Mac Catalyst process,
            // MTLAddDevice() sends allowLibrariesFromOtherPlatforms to the device.
            (void)MTLCopyAllDevices();
            void* metalHandle = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_NOW | RTLD_NOLOAD);
            auto addDevice = reinterpret_cast<void (*)(id)>(dlsym(metalHandle ?: RTLD_DEFAULT, "MTLAddDevice"));
            require(addDevice != nullptr, "host Metal.framework lacks MTLAddDevice");
            addDevice(device);

            bool listed = false;
            for (id<MTLDevice> listedDevice in MTLCopyAllDevices())
                listed |= (listedDevice == device);
            require(listed, "MTLAddDevice did not list NAMDirectDevice in MTLCopyAllDevices()");

            // Exercise archive capability reporting and creation of an empty archive.
            SEL supportsBinaryArchivesSel = sel_registerName("supportsBinaryArchives");
            const BOOL supportsBinaryArchives =
                ((BOOL (*)(id, SEL))objc_msgSend)(device, supportsBinaryArchivesSel);
            require(supportsBinaryArchives == YES, "supportsBinaryArchives must return YES");

            auto* emptyArchiveDesc = [MTLBinaryArchiveDescriptor new];
            NSError* archiveErr = nil;
            id<MTLBinaryArchive> emptyArchive = [device newBinaryArchiveWithDescriptor:emptyArchiveDesc
                                                                                 error:&archiveErr];
            require(emptyArchive != nil && archiveErr == nil,
                    "newBinaryArchiveWithDescriptor: failed for empty archive");

            checkForeignLibraries(device, [NSURL fileURLWithPath:@(argv[2])], [NSURL fileURLWithPath:@(argv[3])]);
            [(id)device unloadShaderCaches];

            // Confirm the registered device can also submit a command buffer.
            id<MTLCommandQueue> queue = [device newCommandQueue];
            require(queue != nil, "newCommandQueue returned nil after Catalyst registration");
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            require(cb != nil, "commandBuffer returned nil after Catalyst registration");
            [cb commit];
            [cb waitUntilCompleted];
            require(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil,
                    "command buffer failed after Catalyst registration");

            // Confirm a transient instance initializes and tears down through -[_MTLDevice dealloc].
            __weak id weakTransient = nil;
            @autoreleasepool {
                id transient = [[cls alloc] initWithAcceleratorPort:hostService];
                require(transient != nil, "transient NAMDirectDevice initWithAcceleratorPort: returned nil");
                weakTransient = transient;
            }
            require(weakTransient == nil, "transient NAMDirectDevice leaked or failed dealloc");

            std::printf("PASS catalyst-mtldevice: platform=%u CFMZEnabled=%d MTLAddDevice+MTLCopyAllDevices ok (%s)\n",
                        platform, mzEnabled, device.name.UTF8String);
            return 0;
        } catch (const std::exception& error) {
            std::fprintf(stderr, "FAIL catalyst-mtldevice: %s\n", error.what());
            return 1;
        }
    }
}
