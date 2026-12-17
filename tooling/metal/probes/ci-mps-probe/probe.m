#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <bsm/libbsm.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void printSession(void)
{
    audit_token_t token = {0};
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    kern_return_t status = task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count);
    printf("session pid=%d uid=%u euid=%u", getpid(), getuid(), geteuid());
    if (status == KERN_SUCCESS) {
        printf(" asid=%u auid=%u", audit_token_to_asid(token), audit_token_to_auid(token));
    } else {
        printf(" asid=unknown task_info=%d", status);
    }

    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    NSString *user = CFBridgingRelease(SCDynamicStoreCopyConsoleUser(NULL, &uid, &gid));
    printf(" console_user=%s", user.UTF8String ?: "none");
    if (user) {
        printf(" console_uid=%u console_gid=%u", uid, gid);
    }
    printf(" os=%s\n", NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);

    const char *const names[] = {
        "DYLD_INSERT_LIBRARIES", "PIANO_METAL_DIRECT", "PIANO_METAL_DIRECT_COMPUTE",
        "PIANO_METAL_DIRECT_RENDER", "PIANO_METAL_DIRECT_RT", "NMB_DEVICE_BASE_NSOBJECT",
        "TU_DARWIN_SERVICE", "PIANO_PHASE3_HOST_TMP",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        printf("env %s=%s\n", names[i], getenv(names[i]) ?: "<unset>");
    }
}

static BOOL printImages(void)
{
    BOOL direct = NO;
    BOOL nam = NO;
    uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count; ++i) {
        const char *path = _dyld_get_image_name(i);
        if (!path) {
            continue;
        }
        BOOL directImage = strstr(path, "libpiano_a830_direct") || strstr(path, "/Direct.bundle/");
        BOOL namImage = strstr(path, "NativeAdrenoMetal") || strstr(path, "libnative_adreno_metal");
        if (directImage || namImage || strstr(path, "/phase3-iokit.dylib") ||
            strstr(path, "/MetalPerformanceShaders.framework/") || strstr(path, "/CoreImage.framework/")) {
            printf("image %s\n", path);
        }
        direct |= directImage;
        nam |= namImage;
    }
    printf("images direct_dylib_or_bundle=%d nam_loaded=%d\n", direct, nam);
    return direct || nam;
}

static BOOL printDevice(const char *label, id<MTLDevice> device)
{
    if (!device) {
        printf("%s class=none mps_supported=0\n", label);
        return NO;
    }

    Class cls = object_getClass(device);
    Dl_info image = {0};
    if (!dladdr((__bridge const void *)cls, &image)) {
        // The installed Direct device class is allocated with objc_allocateClassPair.
        Method method = class_getInstanceMethod(cls, @selector(name));
        if (method) {
            dladdr((const void *)method_getImplementation(method), &image);
        }
    }
    printf("%s class=%s image=%s name=%s registryID=0x%" PRIx64 "\n",
           label, class_getName(cls), image.dli_fname ?: "unknown", device.name.UTF8String ?: "none",
           device.registryID);

    BOOL mps = MPSSupportsMTLDevice(device);
    MTLSize threads = device.maxThreadsPerThreadgroup;
    printf("%s mps_supported=%d maxThreadsPerThreadgroup=%lux%lux%lu argumentBuffersSupport=%lu\n",
           label, mps, threads.width, threads.height, threads.depth,
           (unsigned long)device.argumentBuffersSupport);

    // Include the legacy Mac/Common checks alongside the Apple and Metal families.
    const struct {
        const char *name;
        NSInteger first;
        NSInteger last;
    } families[] = {
        {"Apple", MTLGPUFamilyApple1, MTLGPUFamilyApple11},
        {"Mac", 2001, 2002}, {"Common", 3001, 3003}, {"MacCatalyst", 4001, 4002},
        {"Metal", MTLGPUFamilyMetal3, MTLGPUFamilyMetal4},
    };
    printf("%s supportsFamily", label);
    for (size_t i = 0; i < sizeof families / sizeof families[0]; ++i) {
        for (NSInteger f = families[i].first; f <= families[i].last; ++f) {
            NSInteger number = f >= 5000 ? f - 4998 : f % 1000;
            printf(" %s%ld=%d", families[i].name, (long)number, [device supportsFamily:(MTLGPUFamily)f]);
        }
    }
    putchar('\n');
    return mps;
}

static id<MTLDevice> reportDevices(BOOL *mps, BOOL *direct)
{
    printSession();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
    printf("MTLCreateSystemDefaultDevice count=%d MTLCopyAllDevices count=%lu\n", device != nil,
           (unsigned long)devices.count);
    *mps = printDevice("default", device);
    for (NSUInteger i = 0; i < devices.count; ++i) {
        char label[48];
        snprintf(label, sizeof label, "devices[%lu]", (unsigned long)i);
        printDevice(label, devices[i]);
    }
    *direct = printImages();
    return device;
}

int main(int argc, char *argv[])
{
    @autoreleasepool {
        if (argc == 2 && strcmp(argv[1], "--device") == 0) {
            BOOL mps, direct;
            return reportDevices(&mps, &direct) ? 0 : 1;
        }
        fprintf(stderr, "usage: %s --device\n", argv[0]);
        return 2;
    }
}
