#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <bsm/libbsm.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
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
    const char *imageSource = "class";
    if (!dladdr((__bridge const void *)cls, &image)) {
        // The installed Direct device class is allocated with objc_allocateClassPair.
        imageSource = "name-implementation";
        Method method = class_getInstanceMethod(cls, @selector(name));
        if (!method || !dladdr((const void *)method_getImplementation(method), &image)) {
            imageSource = "unknown";
        }
    }
    printf("%s class=%s image=%s image_source=%s name=%s registryID=0x%" PRIx64 "\n",
           label, class_getName(cls), image.dli_fname ?: "unknown", imageSource,
           device.name.UTF8String ?: "none", device.registryID);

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
    *direct = printImages();
    *mps = printDevice("default", device);
    for (NSUInteger i = 0; i < devices.count; ++i) {
        char label[48];
        snprintf(label, sizeof label, "devices[%lu]", (unsigned long)i);
        printDevice(label, devices[i]);
    }
    return device;
}

static int failure(const char *message)
{
    fprintf(stderr, "probe error: %s\n", message);
    return 1;
}

static void printError(const char *stage, NSError *error)
{
    if (error) {
        fprintf(stderr, "probe error: %s domain=%s code=%ld %s\n", stage, error.domain.UTF8String,
                (long)error.code, error.description.UTF8String);
    }
}

static int runCI(id<MTLDevice> device, NSUInteger size)
{
    CGRect bounds = CGRectMake(0, 0, size, size);
    NSMutableData *pixels = [NSMutableData dataWithLength:size * size * 4];
    uint8_t *input = pixels.mutableBytes;
    for (NSUInteger y = 0; y < size; ++y) {
        for (NSUInteger x = 0; x < size; ++x) {
            NSUInteger i = (y * size + x) * 4;
            input[i] = x < size / 2 ? 240 : 16;
            input[i + 1] = y < size / 2 ? 48 : 200;
            input[i + 2] = 96;
            input[i + 3] = 255;
        }
    }

    puts("ci create Metal context");
    CIContext *context = [CIContext contextWithMTLDevice:device options:nil];
    CIImage *image = [CIImage imageWithBitmapData:pixels bytesPerRow:size * 4 size:bounds.size
                                          format:kCIFormatRGBA8 colorSpace:nil];
    CIImage *blurred = [[image imageByApplyingFilter:@"CIGaussianBlur"
                               withInputParameters:@{kCIInputRadiusKey: @4.0}] imageByCroppingToRect:bounds];
    if (!context || !blurred) {
        return failure("CIContext or CIGaussianBlur output is nil");
    }

    NSMutableData *bitmap = [NSMutableData dataWithLength:pixels.length];
    CIRenderDestination *destination = [[CIRenderDestination alloc] initWithBitmapData:bitmap.mutableBytes
        width:size height:size bytesPerRow:size * 4 format:kCIFormatRGBA8];
    if (!destination) {
        return failure("CI bitmap destination is nil");
    }
    puts("ci render bitmap");
    NSError *startError = nil;
    CIRenderTask *task = [context startTaskToRender:blurred fromRect:bounds toDestination:destination
                                          atPoint:CGPointZero error:&startError];
    printError("CI startTaskToRender", startError);
    if (!task) {
        return startError ? 1 : failure("CI render task is nil");
    }

    NSError *waitError = nil;
    CIRenderInfo *info = [task waitUntilCompletedAndReturnError:&waitError];
    printError("CI waitUntilCompletedAndReturnError", waitError);
    if (!info) {
        return waitError ? 1 : failure("CI render info is nil");
    }

    const uint8_t *output = bitmap.bytes;
    uint64_t checksum = UINT64_C(14695981039346656037);
    for (NSUInteger i = 0; i < bitmap.length; ++i) {
        checksum ^= output[i];
        checksum *= UINT64_C(1099511628211);
    }
    printf("ci %lux%lu radius=4 checksum=0x%016" PRIx64 "\n", size, size, checksum);
    if (output[((size / 2) * size + size / 2) * 4 + 3] == 0) {
        return failure("CI bitmap center is transparent");
    }
    return startError || waitError ? 1 : 0;
}

// The crashing agent's path (pad2 S45/S52 .ips): CIContext createCGImage -> MetalContext::render_intermediate_node
// -> render_processor_node(..., IOSurface, id<MTLTexture>) -> CIBlurProcessor -> MPS "source may not be nil".
// createCGImage renders through IOSurface-backed intermediates; render:toBitmap may not.
static int runCICGImage(id<MTLDevice> device, NSUInteger size, BOOL halfFloat)
{
    CGRect bounds = CGRectMake(0, 0, size, size);
    NSMutableData *pixels = [NSMutableData dataWithLength:size * size * 4];
    uint8_t *input = pixels.mutableBytes;
    for (NSUInteger i = 0; i < size * size; ++i) {
        input[i * 4] = (i % size) < size / 2 ? 240 : 16;
        input[i * 4 + 1] = (i / size) < size / 2 ? 48 : 200;
        input[i * 4 + 2] = 96;
        input[i * 4 + 3] = 255;
    }
    NSDictionary *options = halfFloat ? @{kCIContextWorkingFormat: @(kCIFormatRGBAh)} : nil;
    CIContext *context = [CIContext contextWithMTLDevice:device options:options];
    CIImage *image = [CIImage imageWithBitmapData:pixels bytesPerRow:size * 4 size:bounds.size
                                          format:kCIFormatRGBA8 colorSpace:nil];
    CIImage *blurred = [[image imageByApplyingFilter:@"CIGaussianBlur"
                               withInputParameters:@{kCIInputRadiusKey: @8.0}] imageByCroppingToRect:bounds];
    if (!context || !blurred) {
        return failure("CIContext or CIGaussianBlur output is nil");
    }
    fprintf(stderr, "probe stage: createCGImage %lux%lu working=%s\n", (unsigned long)size, (unsigned long)size,
            halfFloat ? "RGBAh" : "default");
    CGImageRef cg = [context createCGImage:blurred fromRect:bounds];
    if (!cg) {
        return failure("createCGImage returned NULL");
    }
    CFDataRef data = CGDataProviderCopyData(CGImageGetDataProvider(cg));
    const uint8_t *bytes = CFDataGetBytePtr(data);
    uint64_t checksum = UINT64_C(14695981039346656037);
    for (CFIndex i = 0; i < CFDataGetLength(data); ++i) {
        checksum ^= bytes[i];
        checksum *= UINT64_C(1099511628211);
    }
    printf("ci-cgimage %lux%lu working=%s bpc=%zu checksum=0x%016" PRIx64 "\n", (unsigned long)size,
           (unsigned long)size, halfFloat ? "RGBAh" : "default", CGImageGetBitsPerComponent(cg), checksum);
    CFRelease(data);
    CGImageRelease(cg);
    return 0;
}

// IOSurface-backed textures of the formats CI's intermediates use: every nil is printed with its inputs.
static int runIOSurfaceTextures(id<MTLDevice> device)
{
    struct Format { const char *name; MTLPixelFormat format; OSType fourcc; size_t bpe; };
    const struct Format formats[] = {
        {"RGBA8Unorm", MTLPixelFormatRGBA8Unorm, 'RGBA', 4},
        {"BGRA8Unorm", MTLPixelFormatBGRA8Unorm, 'BGRA', 4},
        {"RGBA16Float", MTLPixelFormatRGBA16Float, 'RGhA', 8},
    };
    const NSUInteger sizes[] = {64, 1024};
    const MTLTextureUsage usages[] = {
        MTLTextureUsageShaderRead,
        MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite,
        MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget,
    };
    int nils = 0, made = 0;
    for (size_t f = 0; f < sizeof formats / sizeof formats[0]; ++f) {
        for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; ++s) {
            const NSUInteger size = sizes[s];
            const size_t rowBytes = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, size * formats[f].bpe);
            NSDictionary *props = @{
                (id)kIOSurfaceWidth: @(size), (id)kIOSurfaceHeight: @(size),
                (id)kIOSurfaceBytesPerElement: @(formats[f].bpe), (id)kIOSurfaceBytesPerRow: @(rowBytes),
                (id)kIOSurfacePixelFormat: @(formats[f].fourcc),
            };
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (!surface) {
                printf("iosurface %s %lux%lu IOSurfaceCreate=NULL\n", formats[f].name, (unsigned long)size,
                       (unsigned long)size);
                ++nils;
                continue;
            }
            for (size_t u = 0; u < sizeof usages / sizeof usages[0]; ++u) {
                for (int storage = 0; storage < 2; ++storage) {
                    MTLTextureDescriptor *desc = [MTLTextureDescriptor
                        texture2DDescriptorWithPixelFormat:formats[f].format width:size height:size mipmapped:NO];
                    desc.usage = usages[u];
                    desc.storageMode = storage ? MTLStorageModeManaged : MTLStorageModeShared;
                    id<MTLTexture> texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
                    if (!texture) {
                        ++nils;
                        printf("iosurface NIL %s %lux%lu rowBytes=%zu usage=0x%lx storage=%s\n", formats[f].name,
                               (unsigned long)size, (unsigned long)size, rowBytes, (unsigned long)usages[u],
                               storage ? "managed" : "shared");
                    } else {
                        ++made;
                    }
                }
            }
            CFRelease(surface);
        }
    }
    printf("iosurface textures made=%d nil=%d\n", made, nils);
    return nils ? 1 : 0;
}

static int runMPS(id<MTLDevice> device, BOOL floatTexture)
{
    const NSUInteger size = 64;
    MTLPixelFormat format = floatTexture ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                width:size height:size mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> source = [device newTextureWithDescriptor:desc];
    id<MTLTexture> destination = [device newTextureWithDescriptor:desc];
    if (!source || !destination) {
        return failure("MPS texture allocation returned nil");
    }

    NSUInteger bytesPerPixel = floatTexture ? 8 : 4;
    NSUInteger rowBytes = size * bytesPerPixel;
    NSMutableData *pixels = [NSMutableData dataWithLength:rowBytes * size];
    // A single white texel in a black image, with 0x3c00 encoding half-float 1.0.
    uint8_t *center = (uint8_t *)pixels.mutableBytes + (size / 2) * (rowBytes + bytesPerPixel);
    if (floatTexture) {
        const uint16_t white[] = {0x3c00, 0x3c00, 0x3c00, 0x3c00};
        memcpy(center, white, sizeof white);
    } else {
        memset(center, 255, 4);
    }
    [source replaceRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0
                withBytes:pixels.bytes bytesPerRow:rowBytes];

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    puts("mps initialize Gaussian");
    MPSImageGaussianBlur *blur = [[MPSImageGaussianBlur alloc] initWithDevice:device sigma:2.0];
    if (!command || !blur) {
        return failure("MPS command buffer or blur is nil");
    }
    printf("mps encode %lux%lu sigma=2\n", size, size);
    [blur encodeToCommandBuffer:command sourceTexture:source destinationTexture:destination];
    [command commit];
    [command waitUntilCompleted];
    NSError *error = command.error;
    printf("mps command_buffer status=%ld (%s) error=%s\n", (long)command.status,
           command.status == MTLCommandBufferStatusCompleted ? "completed" : "incomplete",
           error.description.UTF8String ?: "none");
    printError("MPS command buffer", error);
    if (command.status != MTLCommandBufferStatusCompleted && !error) {
        return failure("MPS command buffer did not complete");
    }
    return error || command.status != MTLCommandBufferStatusCompleted ? 1 : 0;
}

static const char *const ciCases[] = {"ci-64", "ci-1024", "ci-cgimage-64", "ci-cgimage-1024", "ci-cgimage-1024-rgbah", NULL};
static const char *const surfaceCases[] = {"iosurface-textures", NULL};
static const char *const mpsCases[] = {"mps-RGBA16Float", "mps-BGRA8Unorm", NULL};

static int childMain(const char *name)
{
    @try {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            return failure("MTLCreateSystemDefaultDevice returned nil");
        }
        printf("case %s device=%s\n", name, object_getClassName(device));
        if (!strcmp(name, ciCases[0]) || !strcmp(name, ciCases[1])) {
            return runCI(device, !strcmp(name, ciCases[0]) ? 64 : 1024);
        }
        if (!strcmp(name, "ci-cgimage-64")) {
            return runCICGImage(device, 64, NO);
        }
        if (!strcmp(name, "ci-cgimage-1024")) {
            return runCICGImage(device, 1024, NO);
        }
        if (!strcmp(name, "ci-cgimage-1024-rgbah")) {
            return runCICGImage(device, 1024, YES);
        }
        if (!strcmp(name, surfaceCases[0])) {
            return runIOSurfaceTextures(device);
        }
        if (!strcmp(name, mpsCases[0]) || !strcmp(name, mpsCases[1])) {
            return runMPS(device, !strcmp(name, mpsCases[0]));
        }
        return failure("unknown child case");
    } @catch (NSException *exception) {
        fprintf(stderr, "probe error: exception %s: %s\n", exception.name.UTF8String,
                exception.reason.UTF8String ?: "unknown");
        return 1;
    }
}

static NSString *failureLine(NSData *data)
{
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    NSString *diagnostic = nil;
    NSString *last = nil;
    for (NSString *line in [text componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        if ([line containsString:@"failed assertion"] || [line containsString:@"MPSImageUnaryKernel.mm"] ||
            [line containsString:@"Assertion failed"]) {
            return line;
        }
        if ([line hasPrefix:@"probe error:"]) {
            diagnostic = line;
        }
        if (line.length) {
            last = line;
        }
    }
    return diagnostic ?: last ?: @"no stderr text";
}

static NSString *runCase(const char *name)
{
    char executable[PATH_MAX];
    uint32_t length = sizeof executable;
    if (_NSGetExecutablePath(executable, &length) != 0) {
        return @"error finding executable path";
    }
    int stream[2];
    if (pipe(stream) < 0) {
        return [NSString stringWithFormat:@"error pipe: %s", strerror(errno)];
    }
    printf("begin %s\n", name);
    pid_t pid = fork();
    if (pid == 0) {
        // Metal and Objective-C may have started threads in the parent. Only
        // call async-signal-safe functions until the child has exec'd.
        close(stream[0]);
        if (dup2(stream[1], STDERR_FILENO) < 0) {
            _exit(126);
        }
        if (stream[1] != STDERR_FILENO) {
            close(stream[1]);
        }
        execl(executable, executable, "--child", name, (char *)NULL);
        static const char message[] = "probe error: exec failed\n";
        (void)write(STDERR_FILENO, message, sizeof message - 1);
        _exit(127);
    }
    int forkError = errno;
    close(stream[1]);
    if (pid < 0) {
        close(stream[0]);
        return [NSString stringWithFormat:@"error fork: %s", strerror(forkError)];
    }

    // Drain before waiting so a verbose framework cannot fill the pipe.
    NSMutableData *diagnostics = [NSMutableData data];
    char buffer[4096];
    int readError = 0;
    for (;;) {
        ssize_t bytes = read(stream[0], buffer, sizeof buffer);
        if (bytes > 0) {
            fwrite(buffer, 1, (size_t)bytes, stderr);
            [diagnostics appendBytes:buffer length:(NSUInteger)bytes];
        } else if (bytes == 0 || errno != EINTR) {
            readError = bytes < 0 ? errno : 0;
            break;
        }
    }
    close(stream[0]);
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        return [NSString stringWithFormat:@"error waitpid: %s", strerror(errno)];
    }
    if (WIFSIGNALED(status)) {
        int signal = WTERMSIG(status);
        printf("end %s pid=%d signal=%d (%s)\n", name, pid, signal, strsignal(signal));
        return [NSString stringWithFormat:@"abort %s signal=%d %@", name, signal, failureLine(diagnostics)];
    }
    printf("end %s pid=%d exit=%d\n", name, pid, WEXITSTATUS(status));
    if (readError) {
        return [NSString stringWithFormat:@"error reading %s stderr: %s", name, strerror(readError)];
    }
    return WEXITSTATUS(status) == 0 ? nil :
        [NSString stringWithFormat:@"error %s exit=%d %@", name, WEXITSTATUS(status), failureLine(diagnostics)];
}

static NSString *runCases(const char *const cases[])
{
    NSMutableArray<NSString *> *failures = [NSMutableArray array];
    for (; *cases; ++cases) {
        NSString *result = runCase(*cases);
        if (result) {
            [failures addObject:result];
        }
    }
    return failures.count ? [failures componentsJoinedByString:@" | "] : nil;
}

int main(int argc, char *argv[])
{
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        setvbuf(stderr, NULL, _IONBF, 0);
        if (argc == 3 && !strcmp(argv[1], "--child")) {
            return childMain(argv[2]);
        }
        const char *mode = argc == 2 ? argv[1] : "";
        if (!strcmp(mode, "--device")) {
            BOOL mps, direct;
            return reportDevices(&mps, &direct) ? 0 : 1;
        }
        if (!strcmp(mode, "--ci")) {
            return runCases(ciCases) ? 1 : 0;
        }
        if (!strcmp(mode, "--mps")) {
            return runCases(mpsCases) ? 1 : 0;
        }
        if (!strcmp(mode, "--iosurface")) {
            return runCases(surfaceCases) ? 1 : 0;
        }
        if (!strcmp(mode, "--all")) {
            BOOL supported, direct;
            id<MTLDevice> device = reportDevices(&supported, &direct);
            NSString *ci = runCases(ciCases);
            NSString *mps = runCases(mpsCases);
            NSString *surfaces = runCases(surfaceCases);
            printf("PROBE device=%s mps_supported=%d ci=%s mps=%s iosurface=%s direct_loaded=%d\n",
                   device ? object_getClassName(device) : "none", supported, (ci ?: @"ok").UTF8String,
                   (mps ?: @"ok").UTF8String, (surfaces ?: @"ok").UTF8String, direct);
            return !device || ci || mps || surfaces ? 1 : 0;
        }
        fprintf(stderr, "usage: %s --device|--ci|--mps|--iosurface|--all\n", argv[0]);
        return 2;
    }
}
