#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <bsm/libbsm.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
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
        "TU_DARWIN_SERVICE", "PIANO_PHASE3_HOST_TMP", "PIANO_NAM_REDIRECT_BUNDLE",
        "PIANO_DIRECT_TRACE_SELECTORS",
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

// CIMetalTextureCreateFromPaddedIOSurface checks the pitch modulo these device
// answers before calling newTextureWithDescriptor:iosurface:plane:. Blur's
// 8-pixel horizontal expansion makes the two widths below expose a bogus 256.
static int runCIPitchPreflight(id<MTLDevice> device)
{
    int bad = 0;
    const char* names[] = {"iosurfaceReadOnlyTextureAlignmentBytes", "iosurfaceTextureAlignmentBytes"};
    for (size_t n = 0; n < 2; ++n) {
        SEL selector = sel_registerName(names[n]);
        NSUInteger alignment = [device respondsToSelector:selector] ?
            ((NSUInteger (*)(id, SEL))objc_msgSend)(device, selector) : 0;
        const NSUInteger widths[] = {72, 1032};
        for (size_t i = 0; i < 2; ++i) {
            const NSUInteger width = widths[i], pitch = width * 8;
            NSDictionary* props = @{
                (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @64,
                (id)kIOSurfaceBytesPerElement: @8, (id)kIOSurfaceBytesPerRow: @(pitch),
                (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_64RGBAHalf),
            };
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            MTLTextureDescriptor* desc = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:width height:64 mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead;
            desc.storageMode = MTLStorageModeShared;
            id<MTLTexture> texture = surface ? [device newTextureWithDescriptor:desc iosurface:surface plane:0] : nil;
            const BOOL accepted = !alignment || pitch % alignment == 0;
            printf("ci-pitch %s alignment=%lu width=%lu pitch=%lu modulo=%lu preflight=%s wrap=%s\n",
                   names[n], (unsigned long)alignment, (unsigned long)width, (unsigned long)pitch,
                   alignment ? (unsigned long)(pitch % alignment) : 0UL, accepted ? "accept" : "REJECT",
                   texture ? "ok" : "NIL");
            bad += !accepted || !texture;
            if (surface) {
                CFRelease(surface);
            }
        }
    }
    return bad ? 1 : 0;
}

// What Core Image hands an image-processor kernel (CIBlurProcessor is one): nil metalTexture here = the pad's abort.
@interface ProbeProcessorKernel : CIImageProcessorKernel
@end
static id<MTLDevice> gProbeDevice;
static void probeSurface(const char *who, IOSurfaceRef surface, MTLPixelFormat format)
{
    if (!surface) {
        printf("%s surface=NULL\n", who);
        return;
    }
    const OSType fourcc = IOSurfaceGetPixelFormat(surface);
    printf("%s surface id=%u %zux%zu bpr=%zu bpe=%zu alloc=%zu planes=%zu fourcc=%c%c%c%c (0x%08x)\n", who,
           IOSurfaceGetID(surface), IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
           IOSurfaceGetBytesPerRow(surface), IOSurfaceGetBytesPerElement(surface), IOSurfaceGetAllocSize(surface),
           IOSurfaceGetPlaneCount(surface), (char)(fourcc >> 24), (char)(fourcc >> 16), (char)(fourcc >> 8),
           (char)fourcc, (unsigned)fourcc);
    const MTLStorageMode modes[] = {MTLStorageModeShared, MTLStorageModeManaged};
    for (int m = 0; m < 2; ++m) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
            width:IOSurfaceGetWidth(surface) height:IOSurfaceGetHeight(surface) mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        desc.storageMode = modes[m];
        id<MTLTexture> t = [gProbeDevice newTextureWithDescriptor:desc iosurface:surface plane:0];
        printf("%s rewrap format=%lu usage=0x7 storage=%s -> %s\n", who, (unsigned long)format,
               m ? "managed" : "shared", t ? object_getClassName(t) : "NIL");
    }
}

@implementation ProbeProcessorKernel
+ (BOOL)processWithInputs:(NSArray<id<CIImageProcessorInput>> *)inputs arguments:(NSDictionary *)arguments
                   output:(id<CIImageProcessorOutput>)output error:(NSError **)error
{
    for (NSUInteger i = 0; i < inputs.count; ++i) {
        id<CIImageProcessorInput> in = inputs[i];
        id<MTLTexture> t = in.metalTexture;
        printf("processor input %lu metalTexture=%s class=%s pixelFormat=%lu usage=0x%lx storage=%lu iosurface=%p "
               "surface=%p baseAddress=%p format=%d region=%.0fx%.0f\n", (unsigned long)i, t ? "yes" : "NIL",
               t ? object_getClassName(t) : "-", t ? (unsigned long)t.pixelFormat : 0UL, t ? (unsigned long)t.usage : 0UL,
               t ? (unsigned long)t.storageMode : 0UL, t ? (void *)t.iosurface : NULL, (void *)in.surface,
               in.baseAddress, (int)in.format, in.region.size.width, in.region.size.height);
    }
    for (NSUInteger i = 0; i < inputs.count; ++i) {
        if (!inputs[i].metalTexture) {
            probeSurface("processor input-nil", inputs[i].surface, MTLPixelFormatRGBA16Float);
            probeSurface("processor input-nil-bgra", inputs[i].surface, MTLPixelFormatBGRA8Unorm);
        }
    }
    if (!output.metalTexture) {
        probeSurface("processor output-nil", output.surface, MTLPixelFormatRGBA16Float);
    }
    id<MTLTexture> o = output.metalTexture;
    printf("processor output metalTexture=%s class=%s commandBuffer=%s surface=%p baseAddress=%p format=%d\n",
           o ? "yes" : "NIL", o ? object_getClassName(o) : "-", output.metalCommandBuffer ? "yes" : "NIL",
           (void *)output.surface, output.baseAddress, (int)output.format);
    if (inputs.count && inputs[0].metalTexture && o && output.metalCommandBuffer) {
        id<MTLBlitCommandEncoder> blit = [output.metalCommandBuffer blitCommandEncoder];
        id<MTLTexture> src = inputs[0].metalTexture;
        NSUInteger w = MIN(src.width, o.width), h = MIN(src.height, o.height);
        [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(w, h, 1) toTexture:o destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
    }
    return YES;
}
@end

static CIImage *probeImage(NSUInteger size)
{
    NSMutableData *pixels = [NSMutableData dataWithLength:size * size * 4];
    uint8_t *input = pixels.mutableBytes;
    for (NSUInteger i = 0; i < size * size; ++i) {
        input[i * 4] = (i % size) < size / 2 ? 240 : 16;
        input[i * 4 + 1] = (i / size) < size / 2 ? 48 : 200;
        input[i * 4 + 2] = 96;
        input[i * 4 + 3] = 255;
    }
    return [CIImage imageWithBitmapData:pixels bytesPerRow:size * 4 size:CGSizeMake(size, size)
                                 format:kCIFormatRGBA8 colorSpace:nil];
}

// A processor kernel with no MPS: prints what CI passes as input/output (separates CI's wrap from CIBlurProcessor).
static int runCIProcessor(id<MTLDevice> device, NSUInteger size, BOOL toTexture)
{
    CGRect bounds = CGRectMake(0, 0, size, size);
    CIContext *context = [CIContext contextWithMTLDevice:device options:nil];
    printf("ci context %s\n", context.description.UTF8String);
    NSError *applyError = nil;
    CIImage *processed = [ProbeProcessorKernel applyWithExtent:bounds inputs:@[probeImage(size)] arguments:@{}
                                                         error:&applyError];
    printError("CIImageProcessorKernel applyWithExtent", applyError);
    if (!processed) {
        return failure("applyWithExtent returned nil");
    }
    if (!toTexture) {
        CGImageRef cg = [context createCGImage:processed fromRect:bounds];
        printf("ci-processor createCGImage=%s\n", cg ? "ok" : "NULL");
        if (cg) {
            CGImageRelease(cg);
        }
        return cg ? 0 : 1;
    }
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:size height:size mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    if (!target || !command) {
        return failure("destination texture or command buffer is nil");
    }
    [context render:processed toMTLTexture:target commandBuffer:command bounds:bounds colorSpace:CGColorSpaceCreateDeviceRGB()];
    [command commit];
    [command waitUntilCompleted];
    printf("ci-processor toMTLTexture status=%ld error=%s\n", (long)command.status,
           command.error.description.UTF8String ?: "none");
    return command.status == MTLCommandBufferStatusCompleted ? 0 : 1;
}

// The blur rendered into an explicit destination texture (no CGImage, no bitmap readback).
static int runCIBlurToTexture(id<MTLDevice> device, NSUInteger size)
{
    CGRect bounds = CGRectMake(0, 0, size, size);
    CIContext *context = [CIContext contextWithMTLDevice:device options:nil];
    CIImage *blurred = [[probeImage(size) imageByApplyingFilter:@"CIGaussianBlur"
                                            withInputParameters:@{kCIInputRadiusKey: @8.0}] imageByCroppingToRect:bounds];
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:size height:size mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    id<MTLCommandBuffer> command = [[device newCommandQueue] commandBuffer];
    if (!target || !command) {
        return failure("destination texture or command buffer is nil");
    }
    fprintf(stderr, "probe stage: CI blur render:toMTLTexture %lux%lu\n", (unsigned long)size, (unsigned long)size);
    [context render:blurred toMTLTexture:target commandBuffer:command bounds:bounds colorSpace:CGColorSpaceCreateDeviceRGB()];
    [command commit];
    [command waitUntilCompleted];
    printf("ci-blur toMTLTexture status=%ld error=%s\n", (long)command.status,
           command.error.description.UTF8String ?: "none");
    return command.status == MTLCommandBufferStatusCompleted ? 0 : 1;
}

// CoreVideo's Metal texture cache over IOSurface-backed pixel buffers: every CVReturn printed.
static int runCVMetalTextureCache(id<MTLDevice> device)
{
    CVMetalTextureCacheRef cache = NULL;
    CVReturn rc = CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, device, NULL, &cache);
    printf("cvmtc CVMetalTextureCacheCreate rc=%d cache=%p\n", rc, (void *)cache);
    if (rc != kCVReturnSuccess || !cache) {
        return 1;
    }
    struct Case { const char *name; OSType type; MTLPixelFormat format; };
    const struct Case cases[] = {
        {"BGRA8", kCVPixelFormatType_32BGRA, MTLPixelFormatBGRA8Unorm},
        {"RGBAHalf", kCVPixelFormatType_64RGBAHalf, MTLPixelFormatRGBA16Float},
    };
    const NSUInteger sizes[] = {64, 1024};
    int bad = 0;
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; ++c) {
        for (size_t s = 0; s < 2; ++s) {
            NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{},
                                    (id)kCVPixelBufferMetalCompatibilityKey: @YES};
            CVPixelBufferRef pb = NULL;
            CVReturn prc = CVPixelBufferCreate(kCFAllocatorDefault, sizes[s], sizes[s], cases[c].type,
                                               (__bridge CFDictionaryRef)attrs, &pb);
            CVMetalTextureRef tex = NULL;
            CVReturn trc = pb ? CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, pb, NULL,
                                                                          cases[c].format, sizes[s], sizes[s], 0, &tex)
                              : kCVReturnError;
            id<MTLTexture> mtl = tex ? CVMetalTextureGetTexture(tex) : nil;
            printf("cvmtc %s %lux%lu CVPixelBufferCreate rc=%d iosurface=%p CreateTextureFromImage rc=%d texture=%s class=%s\n",
                   cases[c].name, (unsigned long)sizes[s], (unsigned long)sizes[s], prc,
                   pb ? (void *)CVPixelBufferGetIOSurface(pb) : NULL, trc, mtl ? "yes" : "NIL",
                   mtl ? object_getClassName(mtl) : "-");
            bad += prc != kCVReturnSuccess || trc != kCVReturnSuccess || !mtl;
            if (tex) {
                CFRelease(tex);
            }
            if (pb) {
                CVPixelBufferRelease(pb);
            }
        }
    }
    CVMetalTextureCacheFlush(cache, 0);
    CFRelease(cache);
    printf("cvmtc failures=%d\n", bad);
    return bad ? 1 : 0;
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


// One- and two-channel formats (icon shadows: CIGaussianBlur on alpha/luminance intermediates). Each format: plain and
// IOSurface-backed textures, views (same format, a same-size reinterpretation, an R-broadcast swizzle), then a CIGaussianBlur
// and a direct MPSImageGaussianBlur per format in their own child, so the failing format is named.
struct ProbeFormat { const char *name; MTLPixelFormat format; OSType fourcc; size_t bpe; MTLPixelFormat viewAs; };
static const struct ProbeFormat probeFormats[] = {
    {"R8Unorm", MTLPixelFormatR8Unorm, 'L008', 1, MTLPixelFormatR8Uint},
    {"RG8Unorm", MTLPixelFormatRG8Unorm, '2C08', 2, MTLPixelFormatRG8Uint},
    {"R16Float", MTLPixelFormatR16Float, 'L00h', 2, MTLPixelFormatR16Uint},
    {"RG16Float", MTLPixelFormatRG16Float, '2C0h', 4, MTLPixelFormatRG16Uint},
    {"A8Unorm", MTLPixelFormatA8Unorm, 'L008', 1, MTLPixelFormatR8Unorm},
};
static const size_t probeFormatCount = sizeof probeFormats / sizeof probeFormats[0];

static const struct ProbeFormat *probeFormatNamed(const char *name)
{
    for (size_t i = 0; i < probeFormatCount; ++i) {
        if (!strcmp(name, probeFormats[i].name)) {
            return &probeFormats[i];
        }
    }
    return NULL;
}

static void probeViews(const char *who, const struct ProbeFormat *f, id<MTLTexture> texture)
{
    id<MTLTexture> same = [texture newTextureViewWithPixelFormat:f->format];
    id<MTLTexture> other = [texture newTextureViewWithPixelFormat:f->viewAs];
    MTLTextureSwizzleChannels broadcast = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                                         MTLTextureSwizzleRed, MTLTextureSwizzleRed);
    id<MTLTexture> swizzled = [texture newTextureViewWithPixelFormat:f->format textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)
                                                             swizzle:broadcast];
    printf("fmt %s %s view-same=%s view-as-%lu=%s view-swizzle=%s\n", f->name, who,
           same ? object_getClassName(same) : "NIL", (unsigned long)f->viewAs, other ? object_getClassName(other) : "NIL",
           swizzled ? object_getClassName(swizzled) : "NIL");
}

static id<MTLTexture> probeFormatTexture(id<MTLDevice> device, const struct ProbeFormat *f, NSUInteger size,
                                         MTLStorageMode storage, MTLTextureUsage usage)
{
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f->format width:size height:size
                                                                                mipmapped:NO];
    desc.usage = usage;
    desc.storageMode = storage;
    return [device newTextureWithDescriptor:desc];
}

static void probeFill(id<MTLTexture> texture, const struct ProbeFormat *f, NSUInteger size)
{
    NSMutableData *bytes = [NSMutableData dataWithLength:size * size * f->bpe];
    uint8_t *p = bytes.mutableBytes;
    for (NSUInteger i = 0; i < size * size * f->bpe; ++i) {
        const NSUInteger x = (i / f->bpe) % size, y = (i / f->bpe) / size;
        p[i] = (x > size / 4 && x < 3 * size / 4 && y > size / 4 && y < 3 * size / 4) ? 0xC0 : 0x10;
    }
    [texture replaceRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0 withBytes:p bytesPerRow:size * f->bpe];
}

static int runFormatTextures(id<MTLDevice> device)
{
    const NSUInteger size = 256;
    const MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget |
                                  MTLTextureUsagePixelFormatView;
    int nils = 0;
    for (size_t i = 0; i < probeFormatCount; ++i) {
        const struct ProbeFormat *f = &probeFormats[i];
        id<MTLTexture> priv = probeFormatTexture(device, f, size, MTLStorageModePrivate, usage);
        id<MTLTexture> shared = probeFormatTexture(device, f, size, MTLStorageModeShared, usage);
        const size_t rowBytes = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, size * f->bpe);
        NSDictionary *props = @{
            (id)kIOSurfaceWidth: @(size), (id)kIOSurfaceHeight: @(size), (id)kIOSurfaceBytesPerElement: @(f->bpe),
            (id)kIOSurfaceBytesPerRow: @(rowBytes), (id)kIOSurfacePixelFormat: @(f->fourcc),
        };
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f->format width:size
                                                                                    height:size mipmapped:NO];
        desc.usage = usage;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> backed = surface ? [device newTextureWithDescriptor:desc iosurface:surface plane:0] : nil;
        printf("fmt %s private=%s shared=%s iosurface=%s(%s)\n", f->name, priv ? object_getClassName(priv) : "NIL",
               shared ? object_getClassName(shared) : "NIL", surface ? "made" : "NULL",
               backed ? object_getClassName(backed) : "NIL");
        nils += !priv + !shared + !backed;
        if (priv) {
            probeViews("private", f, priv);
        }
        if (shared) {
            probeViews("shared", f, shared);
        }
        if (backed) {
            probeViews("iosurface", f, backed);
        }
        if (surface) {
            CFRelease(surface);
        }
    }
    printf("fmt textures nil=%d\n", nils);
    return nils ? 1 : 0;
}

static int runFormatCIBlur(id<MTLDevice> device, const struct ProbeFormat *f)
{
    const NSUInteger size = 256;
    CGRect bounds = CGRectMake(0, 0, size, size);
    id<MTLTexture> source = probeFormatTexture(device, f, size, MTLStorageModeShared, MTLTextureUsageShaderRead);
    id<MTLTexture> target = probeFormatTexture(device, f, size, MTLStorageModePrivate,
                                               MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
                                               MTLTextureUsageRenderTarget);
    if (!source || !target) {
        return failure("format source or destination texture is nil");
    }
    probeFill(source, f, size);
    CIImage *input = [CIImage imageWithMTLTexture:source options:@{kCIImageColorSpace: [NSNull null]}];
    printf("fmt %s ci input=%s\n", f->name, input ? "ok" : "NIL");
    if (!input) {
        return 1;
    }
    CIContext *context = [CIContext contextWithMTLDevice:device options:nil];
    CIImage *blurred = [[input imageByApplyingFilter:@"CIGaussianBlur" withInputParameters:@{kCIInputRadiusKey: @8.0}]
        imageByCroppingToRect:bounds];
    id<MTLCommandBuffer> command = [[device newCommandQueue] commandBuffer];
    fprintf(stderr, "probe stage: CI blur %s render:toMTLTexture %lux%lu\n", f->name, (unsigned long)size,
            (unsigned long)size);
    CIRenderDestination *destination = [[CIRenderDestination alloc] initWithMTLTexture:target commandBuffer:command];
    destination.colorSpace = nil;  // no color matching for one- and two-channel data
    NSError *taskError = nil;
    CIRenderTask *task = [context startTaskToRender:blurred fromRect:bounds toDestination:destination atPoint:CGPointZero
                                              error:&taskError];
    printError("CI startTaskToRender", taskError);
    [command commit];
    [task waitUntilCompletedAndReturnError:&taskError];
    [command waitUntilCompleted];
    printf("fmt %s ci-blur task=%s status=%ld error=%s\n", f->name, task ? "ok" : "NIL", (long)command.status,
           command.error.description.UTF8String ?: "none");
    return task && command.status == MTLCommandBufferStatusCompleted ? 0 : 1;
}

static int runFormatMPSBlur(id<MTLDevice> device, const struct ProbeFormat *f)
{
    const NSUInteger size = 256;
    id<MTLTexture> source = probeFormatTexture(device, f, size, MTLStorageModeShared, MTLTextureUsageShaderRead);
    id<MTLTexture> target = probeFormatTexture(device, f, size, MTLStorageModePrivate,
                                               MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    if (!source || !target) {
        return failure("format source or destination texture is nil");
    }
    probeFill(source, f, size);
    MPSImageGaussianBlur *blur = [[MPSImageGaussianBlur alloc] initWithDevice:device sigma:4.0f];
    id<MTLCommandBuffer> command = [[device newCommandQueue] commandBuffer];
    fprintf(stderr, "probe stage: MPS blur %s %lux%lu\n", f->name, (unsigned long)size, (unsigned long)size);
    [blur encodeToCommandBuffer:command sourceTexture:source destinationTexture:target];
    [command commit];
    [command waitUntilCompleted];
    printf("fmt %s mps-blur status=%ld error=%s\n", f->name, (long)command.status,
           command.error.description.UTF8String ?: "none");
    return command.status == MTLCommandBufferStatusCompleted ? 0 : 1;
}

static const char *const ciCases[] = {"ci-64", "ci-1024", "ci-cgimage-64", "ci-cgimage-1024", "ci-cgimage-1024-rgbah", NULL};
static const char *const surfaceCases[] = {"iosurface-textures", "ci-pitch-preflight", "cvmtc", "ci-processor-cgimage", "ci-processor-texture", "ci-blur-texture", NULL};
static const char *const formatCases[] = {"fmt-textures", "ci-blur-R8Unorm", "ci-blur-RG8Unorm", "ci-blur-R16Float",
    "ci-blur-RG16Float", "ci-blur-A8Unorm", "mps-blur-R8Unorm", "mps-blur-RG8Unorm", "mps-blur-R16Float", "mps-blur-RG16Float",
    "mps-blur-A8Unorm", NULL};
static const char *const mpsCases[] = {"mps-RGBA16Float", "mps-BGRA8Unorm", NULL};

static int childMain(const char *name)
{
    @try {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            return failure("MTLCreateSystemDefaultDevice returned nil");
        }
        gProbeDevice = device;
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
        if (!strcmp(name, "ci-pitch-preflight")) {
            return runCIPitchPreflight(device);
        }
        if (!strcmp(name, "cvmtc")) {
            return runCVMetalTextureCache(device);
        }
        if (!strcmp(name, "ci-processor-cgimage")) {
            return runCIProcessor(device, 256, NO);
        }
        if (!strcmp(name, "ci-processor-texture")) {
            return runCIProcessor(device, 256, YES);
        }
        if (!strcmp(name, "ci-blur-texture")) {
            return runCIBlurToTexture(device, 256);
        }
        if (!strcmp(name, "fmt-textures")) {
            return runFormatTextures(device);
        }
        if (!strncmp(name, "ci-blur-", 8) && probeFormatNamed(name + 8)) {
            return runFormatCIBlur(device, probeFormatNamed(name + 8));
        }
        if (!strncmp(name, "mps-blur-", 9) && probeFormatNamed(name + 9)) {
            return runFormatMPSBlur(device, probeFormatNamed(name + 9));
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
        if (!strcmp(mode, "--redirect-check")) {
            const char* expected = getenv("PIANO_NAM_REDIRECT_BUNDLE");
            if (!expected || !*expected) {
                fprintf(stderr, "PIANO_NAM_REDIRECT_BUNDLE is required\n");
                return 2;
            }
            NSString* requested = [NSString stringWithFormat:@"/System/Library/Extensions/%@",
                                   @(expected).lastPathComponent];
            NSBundle* bundle = [NSBundle bundleWithPath:requested];
            NSString* executable = bundle.executablePath;
            printf("redirect bundle=%s executable=%s\n", bundle.bundlePath.fileSystemRepresentation,
                   executable.fileSystemRepresentation);
            char expectedPath[PATH_MAX], executablePath[PATH_MAX];
            if (!realpath(expected, expectedPath) || !realpath(executable.fileSystemRepresentation, executablePath)) {
                fprintf(stderr, "redirect realpath failed: %s\n", strerror(errno));
                return 1;
            }
            const size_t rootLength = strlen(expectedPath);
            return !strncmp(executablePath, expectedPath, rootLength) && executablePath[rootLength] == '/' ? 0 : 1;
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
        if (!strcmp(mode, "--formats")) {
            return runCases(formatCases) ? 1 : 0;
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
        fprintf(stderr, "usage: %s --device|--ci|--mps|--iosurface|--formats|--all|--redirect-check\n", argv[0]);
        return 2;
    }
}
