// SPDX-License-Identifier: GPL-2.0-or-later
// npu-coreml-probe: the D1 probe of the NPU lane (REA 2026-12-16).
// One binary, one stable line per fact, in this order:
//   compute devices = cpu, gpu            the MLAllComputeDevices() list (the REA's root-cause branch:
//                                         "cpu, gpu" = the ANE registry is empty for our identity;
//                                         a neural-engine entry = the other branch, present-but-unopenable)
//   dense op = <name> (<type>)            the first conv/matmul layer of the model (MLComputePlan structure)
//   dense op support[<dev>] = ...         per device: whether the plan says the device can run that op
//   dense op preferred = <dev>            the plan's preferred device for it
//   cpu inferences/s = X                  N timed predictions, computeUnits .cpuOnly
//   gpu inferences/s = Y                  N timed predictions, computeUnits .cpuAndGPU
//   fastrpc ready = <text>                machdep.piano_fastrpc_ready, the world-readable line (stage name,
//                                         up flag, last error only; absent when the sysctl does not exist)
//   fastrpc state = <text>                machdep.piano_fastrpc_state (root only: "needs root (sudo
//                                         npu-coreml-probe ...)" on EPERM, absent when it does not exist)
//   htp roundtrip/s = Z                   N timed calculator_add round trips over the PianoFastrpc user
//                                         client (the B3 gate's skel; a round trip, not an inference)
//   htp = not available (<reason>)        when the driver or the module open fails; no rate is invented
//
// `vision` mode answers the owner question "do Apple's built-in Vision features still work without the
// neural engine, and how fast" (2026-12-16). One line per fact, in this order:
//   image = ...                           the input: a path from --image, or the runtime-synthesised image
//   vision <name> devices[<stage>] = ...  the compute devices Vision supports per compute stage (main,
//                                         postProcessing); "unavailable (...)" when the request does not
//                                         expose them - this is the line that shows whether Vision lists
//                                         a neural engine on this identity
//   vision <name> = works|fails, ...      the result count, then first/median/max latency of N runs after
//                                         one warm-up (first = the warm-up, which pays the model load)
//   vision <name> [cpu|gpu] = ...         the same request forced onto that device (MLComputeDevice class)
//   vision text-* strings/match = ...     what Live Text read and whether it matches what was drawn
//   vision person-* note = ...            the synthetic input has no person: mask content not judged
// names: foreground-mask (VNGenerateForegroundInstanceMaskRequest), text-accurate and text-fast
// (VNRecognizeTextRequest), classify (VNClassifyImageRequest), person-balanced and person-accurate
// (VNGeneratePersonSegmentationRequest).
//
// `--mps-device` implements steps 1+2 of the REA's read-only tablet read set (REA-coreml-gpu-fail.md,
// 2026-12-16): what the default MTLDevice answers to the MPS device gates. On the pad the device is
// NAMDirectDevice; the host's Apple GPU answers as the control. One line per fact, in this order:
//   mps failure reporting = ...                the ambient MTL_DEBUG_LAYER state (the probe does not
//                                             force the validation layer on: it would wrap the device)
//   mps MTLReportFailureTypeEnabled symbol = present|absent   the private symbol's visibility
//   mps class = ...                            NSStringFromClass([MTLCreateSystemDefaultDevice() class])
//   mps MPSSupportsMTLDevice = 0|1             the gate itself (== MPSDevice::GetMPSDevice != nil)
//   mps supportsFamily[<f>] = 0|1              f = 1001..1011, 3001..3003, 5001
//   mps gpuCoreCount responds = 0|1, then mps gpuCoreCount = <n> or unavailable (no selector)
//   mps maxComputeThreadgroupMemory / maxTextureLayers / maxThreadgroupMemoryLength = <n>|unavailable
//   mps name = ...   /   mps isLowPower = 0|1
//   mps <supportsX> = responds=0|1, value=<0|1|unavailable>   the 17 private supports* SPIs, in the
//                                             capture's query order (05-log-stream.txt:101-117)
//   mps MPSMatrixMultiplication = nil|non-nil  the 4x4 init of read-set step 2 (alpha 1, beta 0)
//   mps MPSCNNConvolution = nil|non-nil        a tiny 1x1 descriptor via initWithDevice:weights:
// A missing selector never crashes: every private query is guarded by respondsToSelector: and called
// through objc_msgSend only when the device answers it.
//
// Usage: npu-coreml-probe [--model PATH.mlmodelc] [--predictions N] [--htp-roundtrips N]
//   --model           a compiled Core ML model directory; omit it to print only the device and sysctl lines
//   --predictions     predictions per compute-unit run (default 500)
//   --htp-roundtrips  calculator round trips (default 1000)
//        npu-coreml-probe vision [--image PATH] [--vision-runs N]
//   --image           an owner-supplied photo for the vision requests; omit it to synthesise one at run
//                     time (three lines of large dark text on a light background + one high-contrast
//                     solid disc on a plain background; nothing is downloaded and no photo is committed)
//   --vision-runs     timed runs per request per device choice after the warm-up (default 5)
//        npu-coreml-probe --mps-device
// Built by build.sh (arm64e, host SDK); the FastRPC port's C sources compile in beside this file, so the
// probe carries no dylib dependency. The binary, the model and the compiled model are never committed.
#import <Foundation/Foundation.h>
#import <CoreML/CoreML.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <Vision/Vision.h>
#import <CoreText/CoreText.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#include <remote.h>
#include <AEEStdErr.h>
#include <cdsprpc_darwin.h>
#include <hello_module.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

// Seconds between two mach_absolute_time() stamps (the probe stays C-clean at link time: no C++ runtime).
static double seconds_between(uint64_t start, uint64_t end) {
    static mach_timebase_info_data_t info = {0, 0};
    if (info.denom == 0) mach_timebase_info(&info);
    return (double)(end - start) * (double)info.numer / (double)info.denom / 1e9;
}

static NSString *deviceName(id<MLComputeDeviceProtocol> device) {
    if ([device isKindOfClass:[MLCPUComputeDevice class]]) return @"cpu";
    if ([device isKindOfClass:[MLGPUComputeDevice class]]) return @"gpu";
    if ([device isKindOfClass:[MLNeuralEngineComputeDevice class]]) return @"ane";
    return NSStringFromClass([device class]);
}

static BOOL listHasClass(NSArray<id<MLComputeDeviceProtocol>> *list, Class cls) {
    for (id<MLComputeDeviceProtocol> device in list)
        if ([device isKindOfClass:cls]) return YES;
    return NO;
}

static Class classForName(NSString *name) {
    if ([name isEqualToString:@"cpu"]) return [MLCPUComputeDevice class];
    if ([name isEqualToString:@"gpu"]) return [MLGPUComputeDevice class];
    if ([name isEqualToString:@"ane"]) return [MLNeuralEngineComputeDevice class];
    return Nil;
}

static void printComputeDevices(NSArray<id<MLComputeDeviceProtocol>> *devices) {
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    for (id<MLComputeDeviceProtocol> device in devices) [names addObject:deviceName(device)];
    printf("compute devices = %s\n", names.count ? [[names componentsJoinedByString:@", "] UTF8String] : "<none>");
}

// The first layer whose type names a dense op (conv or matmul); nil when the model has none.
static MLModelStructureNeuralNetworkLayer *firstDenseOp(NSArray<MLModelStructureNeuralNetworkLayer *> *layers) {
    static NSSet<NSString *> *matmulTypes = nil;
    static dispatch_once_t once = 0;
    dispatch_once(&once, ^{
        matmulTypes = [NSSet setWithArray:@[@"innerproduct", @"dot", @"batchedmatmul", @"matmul"]];
    });
    for (MLModelStructureNeuralNetworkLayer *layer in layers) {
        // The plan reports types in snake_case ("inner_product"); compare without separators.
        NSString *type = [[layer.type lowercaseString] stringByReplacingOccurrencesOfString:@"_" withString:@""];
        if ([type containsString:@"conv"] || [matmulTypes containsObject:type]) return layer;
    }
    return nil;
}

static void printPlanSupport(NSURL *modelURL, NSArray<id<MLComputeDeviceProtocol>> *devices) {
    __block MLComputePlan *plan = nil;
    __block NSError *planError = nil;
    MLModelConfiguration *config = [[MLModelConfiguration alloc] init];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [MLComputePlan loadContentsOfURL:modelURL configuration:config completionHandler:^(MLComputePlan *p, NSError *e) {
        plan = p; planError = e; dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (!plan) {
        fprintf(stderr, "npu-coreml-probe: compute plan failed: %s\n", planError.localizedDescription.UTF8String ?: "unknown");
        return;
    }
    MLModelStructureNeuralNetwork *nn = plan.modelStructure.neuralNetwork;
    MLModelStructureNeuralNetworkLayer *dense = nn ? firstDenseOp(nn.layers) : nil;
    if (!dense) {
        printf("dense op = none found\n");
        return;
    }
    printf("dense op = %s (%s)\n", dense.name.UTF8String, dense.type.UTF8String);
    MLComputePlanDeviceUsage *usage = [plan computeDeviceUsageForNeuralNetworkLayer:dense];
    for (id<MLComputeDeviceProtocol> device in devices) {
        BOOL supported = NO;
        if (usage) {
            Class cls = classForName(deviceName(device));
            supported = cls != Nil && listHasClass(usage.supportedComputeDevices, cls);
        }
        printf("dense op support[%s] = %s\n", deviceName(device).UTF8String, supported ? "supported" : "not supported");
    }
    printf("dense op preferred = %s\n", usage.preferredComputeDevice ? deviceName(usage.preferredComputeDevice).UTF8String : "<none>");
}

static double timePredictions(NSURL *modelURL, MLComputeUnits units, NSInteger count) {
    MLModelConfiguration *config = [[MLModelConfiguration alloc] init];
    config.computeUnits = units;
    NSError *error = nil;
    MLModel *model = [MLModel modelWithContentsOfURL:modelURL configuration:config error:&error];
    const char *label = units == MLComputeUnitsCPUOnly ? "cpu" : "gpu";
    if (!model) {
        fprintf(stderr, "npu-coreml-probe: %s model load failed: %s\n", label, error.localizedDescription.UTF8String ?: "unknown");
        printf("%s inferences/s = unavailable (model load failed)\n", label);
        return -1.0;
    }
    NSString *inputName = model.modelDescription.inputDescriptionsByName.allKeys.firstObject;
    if (!inputName) {
        fprintf(stderr, "npu-coreml-probe: %s model has no input feature\n", label);
        printf("%s inferences/s = unavailable (no input feature)\n", label);
        return -1.0;
    }
    MLMultiArray *input = nil;
    {
        NSArray<NSNumber *> *shape =
            model.modelDescription.inputDescriptionsByName[inputName].multiArrayConstraint.shape;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        NSError *arrayError = nil;
        input = [[MLMultiArray alloc] initWithShape:shape dataType:MLMultiArrayDataTypeFloat32 error:&arrayError];
        if (input) {
            float *data = (float *)input.dataPointer;
            for (NSInteger i = 0; i < (NSInteger)input.count; i++) data[i] = 0.5f;
        }
#pragma clang diagnostic pop
        if (!input) {
            fprintf(stderr, "npu-coreml-probe: %s input array failed: %s\n", label, arrayError.localizedDescription.UTF8String ?: "unknown");
            printf("%s inferences/s = unavailable (input array failed)\n", label);
            return -1.0;
        }
    }
    MLDictionaryFeatureProvider *provider =
        [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{inputName: input} error:&error];
    if (!provider) {
        fprintf(stderr, "npu-coreml-probe: %s provider failed: %s\n", label, error.localizedDescription.UTF8String ?: "unknown");
        printf("%s inferences/s = unavailable (provider failed)\n", label);
        return -1.0;
    }
    const uint64_t start = mach_absolute_time();
    NSInteger completed = 0;
    for (NSInteger i = 0; i < count; i++) {
        NSError *predError = nil;
        id<MLFeatureProvider> out = [model predictionFromFeatures:provider error:&predError];
        if (!out) {
            fprintf(stderr, "npu-coreml-probe: %s prediction %ld failed: %s\n", label, (long)i,
                    predError.localizedDescription.UTF8String ?: "unknown");
            break;
        }
        completed++;
    }
    double elapsed = seconds_between(start, mach_absolute_time());
    if (elapsed <= 0.0) elapsed = 1e-9;
    printf("%s inferences/s = %.1f\n", label, (double)completed / elapsed);
    return completed / elapsed;
}

// The world-readable ready line (machdep.piano_fastrpc_ready): stage, up flag and last error only - the
// kext registers it without the root check the full state's text needs (it carries pool addresses).
static void printFastrpcReady(void) {
    char text[256];
    size_t size = sizeof text;
    if (sysctlbyname("machdep.piano_fastrpc_ready", text, &size, NULL, 0) == 0) {
        text[size ? size - 1 : 0] = 0;
        printf("fastrpc ready = %s\n", text);
    } else {
        printf("fastrpc ready = %s\n", errno == ENOENT ? "absent" : "unreadable");
        if (errno != ENOENT) fprintf(stderr, "npu-coreml-probe: sysctl read failed: errno %d\n", errno);
    }
}

static void printFastrpcState(void) {
    char text[1024];
    size_t size = sizeof text;
    if (sysctlbyname("machdep.piano_fastrpc_state", text, &size, NULL, 0) == 0) {
        text[size ? size - 1 : 0] = 0;
        printf("fastrpc state = %s\n", text);
    } else if (errno == ENOENT) {
        printf("fastrpc state = absent\n");
    } else if (errno == EPERM) {
        printf("fastrpc state = needs root (sudo npu-coreml-probe ...)\n");
    } else {
        printf("fastrpc state = unreadable\n");
        fprintf(stderr, "npu-coreml-probe: sysctl read failed: errno %d\n", errno);
    }
}

// The B3 gate's round trip: open the calculator module through the user client and time calculator_add.
// A round trip over FastRPC, not an inference; the label says so.
static void runHtpRoundTrips(NSInteger count) {
    PfTransport *transport = pf_darwin_open();
    if (!transport) {
        printf("htp = not available (driver absent)\n");
        return;
    }
    pf_transport_override = transport;
    char module[128], uri[320];
    int rc = 0;
    remote_handle handle = INVALID_HANDLE;
    if (pf_hello_module(NULL, module, sizeof module) || pf_hello_uri(module, uri, sizeof uri)) {
        printf("htp = not available (module name)\n");
    } else if ((rc = remote_handle_open(uri, &handle))) {
        printf("htp = not available (open failed 0x%x)\n", (unsigned)rc);
    } else {
        int a = 2, b = 3, c = 0;
        remote_arg pra[3];
        pra[0].buf.pv = &a; pra[0].buf.nLen = sizeof a;
        pra[1].buf.pv = &b; pra[1].buf.nLen = sizeof b;
        pra[2].buf.pv = &c; pra[2].buf.nLen = sizeof c;
        uint32_t scalars = REMOTE_SCALARS_MAKE(PF_HELLO_ADD_METHOD, 2, 1);
        rc = remote_handle_invoke(handle, scalars, pra);           // one warm round trip
        if (rc) {
            printf("htp = not available (warm invoke failed 0x%x)\n", (unsigned)rc);
        } else {
            const uint64_t start = mach_absolute_time();
            NSInteger completed = 0;
            for (NSInteger i = 0; i < count; i++) {
                c = 0;
                if (remote_handle_invoke(handle, scalars, pra)) break;
                completed++;
            }
            double elapsed = seconds_between(start, mach_absolute_time());
            if (elapsed <= 0.0) elapsed = 1e-9;
            printf("htp roundtrip/s = %.1f\n", (double)completed / elapsed);
        }
        const int closed = remote_handle_close(handle);
        if (closed) fprintf(stderr, "npu-coreml-probe: remote_handle_close failed: 0x%x\n", (unsigned)closed);
    }
    pf_transport_override = NULL;
    const kern_return_t ioClosed = IOServiceClose((io_connect_t)transport->ctx);
    free(transport);
    if (ioClosed != KERN_SUCCESS) fprintf(stderr, "npu-coreml-probe: IOServiceClose failed: 0x%x\n", (unsigned)ioClosed);
}

// ---- vision mode (owner question 2026-12-16: do Apple's built-in Vision features still work, and how
// fast, on an identity with no Apple Neural Engine) ----

// The text the synthesised image draws; Live Text must read these back (nothing here is a real photo or
// a real person; the strings are fixed probe markers).
static NSArray<NSString *> *visionDrawnLines(void) {
    return @[@"PIANO VISION PROBE", @"LIVE TEXT SECOND LINE", @"LIVE TEXT THIRD LINE"];
}

// One high-contrast foreground object (a solid dark disc) on a plain light background plus three lines of
// large dark text, drawn with Core Graphics / Core Text at run time. Nothing is downloaded; the image
// exists only inside this process.
static CGImageRef synthesizeVisionImage(size_t *outWidth, size_t *outHeight) {
    const size_t width = 1600, height = 1200;
    CGColorSpaceRef colorSpace = CGColorSpaceCreateDeviceRGB();
    CGContextRef context =
        CGBitmapContextCreate(NULL, width, height, 8, 0, colorSpace, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(colorSpace);
    if (!context) return NULL;
    CGContextSetRGBFillColor(context, 1.0, 1.0, 1.0, 1.0);
    CGContextFillRect(context, CGRectMake(0.0, 0.0, width, height));
    // the foreground object: a solid disc, away from the text, on the plain background
    CGContextSetRGBFillColor(context, 0.0, 0.0, 0.0, 1.0);
    CGContextFillEllipseInRect(context, CGRectMake(1150.0, 120.0, 360.0, 360.0));
    // three lines of large dark text (Core Text) in the upper area
    CTFontRef font = CTFontCreateWithName(CFSTR("Helvetica-Bold"), 72.0, NULL);
    CGColorRef dark = CGColorCreateGenericRGB(0.05, 0.05, 0.05, 1.0);
    NSDictionary<NSAttributedStringKey, id> *attributes = @{
        (__bridge NSString *)kCTFontAttributeName: (__bridge id)font,
        (__bridge NSString *)kCTForegroundColorAttributeName: (__bridge id)dark,
    };
    CGColorRelease(dark);
    if (font) {
        const CGFloat lineY[] = {1020.0, 920.0, 820.0};
        NSArray<NSString *> *lines = visionDrawnLines();
        for (NSUInteger i = 0; i < lines.count && i < sizeof lineY / sizeof lineY[0]; i++) {
            NSAttributedString *string =
                [[NSAttributedString alloc] initWithString:lines[i] attributes:attributes];
            CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)string);
            CGContextSetTextPosition(context, 80.0, lineY[i]);
            CTLineDraw(line, context);
            CFRelease(line);
        }
    }
    CGImageRef image = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    if (font) CFRelease(font);
    if (outWidth) *outWidth = width;
    if (outHeight) *outHeight = height;
    return image;
}

static CGImageRef loadVisionImage(NSString *path, size_t *outWidth, size_t *outHeight) {
    CGImageSourceRef source =
        CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], NULL);
    if (!source) return NULL;
    CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, NULL);
    CFRelease(source);
    if (image) {
        if (outWidth) *outWidth = CGImageGetWidth(image);
        if (outHeight) *outHeight = CGImageGetHeight(image);
    }
    return image;
}

static double medianOf(NSArray<NSNumber *> *values) {
    NSArray<NSNumber *> *sorted = [values sortedArrayUsingSelector:@selector(compare:)];
    NSUInteger count = sorted.count;
    if (count == 0) return 0.0;
    if (count % 2 == 1) return sorted[count / 2].doubleValue;
    return (sorted[count / 2 - 1].doubleValue + sorted[count / 2].doubleValue) / 2.0;
}

// Result-count segments, one per request family.
static NSString *foregroundMaskSummary(VNRequest *request) {
    VNInstanceMaskObservation *observation =
        ((VNGenerateForegroundInstanceMaskRequest *)request).results.firstObject;
    if (!observation) return @"instances = 0";
    CVPixelBufferRef mask = observation.instanceMask;
    return [NSString stringWithFormat:@"instances = %lu, mask = %zux%zu",
            (unsigned long)observation.allInstances.count,
            mask ? (size_t)CVPixelBufferGetWidth(mask) : (size_t)0,
            mask ? (size_t)CVPixelBufferGetHeight(mask) : (size_t)0];
}

static NSString *textSummary(VNRequest *request) {
    return [NSString stringWithFormat:@"observations = %lu",
            (unsigned long)((VNRecognizeTextRequest *)request).results.count];
}

static NSString *classifySummary(VNRequest *request) {
    return [NSString stringWithFormat:@"classifications = %lu",
            (unsigned long)((VNClassifyImageRequest *)request).results.count];
}

static NSString *personSummary(VNRequest *request) {
    VNPixelBufferObservation *observation =
        ((VNGeneratePersonSegmentationRequest *)request).results.firstObject;
    CVPixelBufferRef mask = observation.pixelBuffer;
    if (!mask) return @"mask = none";
    return [NSString stringWithFormat:@"mask = %zux%zu", (size_t)CVPixelBufferGetWidth(mask),
            (size_t)CVPixelBufferGetHeight(mask)];
}

// What Live Text read back, and whether it matches what the synthesised image drew.
static NSString *normalizeText(NSString *string) {
    NSString *trimmed = [string stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSString *collapsed = [[trimmed componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]
                           componentsJoinedByString:@" "];
    return [collapsed uppercaseString];
}

static void printTextStrings(NSString *name, VNRequest *request, NSArray<NSString *> *drawn);

static void textAccurateStrings(VNRequest *request) {
    printTextStrings(@"text-accurate", request, visionDrawnLines());
}

static void textFastStrings(VNRequest *request) {
    printTextStrings(@"text-fast", request, visionDrawnLines());
}

static void printTextStrings(NSString *name, VNRequest *request, NSArray<NSString *> *drawn) {
    NSArray<VNRecognizedTextObservation *> *observations = ((VNRecognizeTextRequest *)request).results;
    NSMutableArray<NSString *> *observed = [NSMutableArray array];
    for (VNRecognizedTextObservation *observation in observations) {
        VNRecognizedText *candidate = [observation topCandidates:1].firstObject;
        if (candidate) [observed addObject:candidate.string];
    }
    if (observed.count == 0) {
        printf("vision %s strings = <none>\n", name.UTF8String);
    } else {
        NSMutableArray<NSString *> *quoted = [NSMutableArray array];
        for (NSString *string in observed) [quoted addObject:[NSString stringWithFormat:@"\"%@\"", string]];
        printf("vision %s strings = %s\n", name.UTF8String, [[quoted componentsJoinedByString:@" | "] UTF8String]);
    }
    NSMutableSet<NSString *> *observedNormalized = [NSMutableSet set];
    for (NSString *string in observed) [observedNormalized addObject:normalizeText(string)];
    NSUInteger matched = 0;
    for (NSString *line in drawn)
        if ([observedNormalized containsObject:normalizeText(line)]) matched++;
    const char *verdict = matched == drawn.count ? "yes" : (matched > 0 ? "partial" : "no");
    printf("vision %s match = %s\n", name.UTF8String, verdict);
}

// One request entry: the supported devices per compute stage, then the request three ways - default,
// forced CPU, forced GPU - each as one warm-up (its latency is the "first" number; model load is part of
// what the owner experiences) plus N timed runs, reported as median and max. Every run gets a fresh
// VNImageRequestHandler: a handler reused across performs answers later requests from its cached
// observations (sub-millisecond "latencies" that measure nothing), so the timer would not see the work.
static void runVisionRequest(NSString *name, VNRequest *(^factory)(void), CGImageRef image,
                             NSArray<id<MLComputeDeviceProtocol>> *devices, NSInteger runs,
                             NSString *(*summary)(VNRequest *request), void (*afterDefault)(VNRequest *request)) {
    NSError *deviceError = nil;
    NSDictionary<VNComputeStage, NSArray<id<MLComputeDeviceProtocol>> *> *supported =
        [factory() supportedComputeStageDevicesAndReturnError:&deviceError];
    if (!supported) {
        printf("vision %s devices = unavailable (%s %ld: %s)\n", name.UTF8String,
               deviceError.domain.UTF8String ?: "unknown", (long)deviceError.code,
               deviceError.localizedDescription.UTF8String ?: "unknown");
    } else if (supported.count == 0) {
        printf("vision %s devices = none reported\n", name.UTF8String);
    } else {
        NSArray<VNComputeStage> *stages = [supported.allKeys sortedArrayUsingSelector:@selector(compare:)];
        for (VNComputeStage stage in stages) {
            NSMutableArray<NSString *> *stageNames = [NSMutableArray array];
            for (id<MLComputeDeviceProtocol> device in supported[stage])
                [stageNames addObject:deviceName(device)];
            printf("vision %s devices[%s] = %s\n", name.UTF8String, stage.UTF8String,
                   stageNames.count ? [[stageNames componentsJoinedByString:@", "] UTF8String] : "<none>");
        }
    }
    id<MLComputeDeviceProtocol> cpuDevice = nil, gpuDevice = nil;
    for (id<MLComputeDeviceProtocol> device in devices) {
        if (!cpuDevice && [device isKindOfClass:[MLCPUComputeDevice class]]) cpuDevice = device;
        if (!gpuDevice && [device isKindOfClass:[MLGPUComputeDevice class]]) gpuDevice = device;
    }
    for (NSInteger mode = 0; mode < 3; mode++) {
        NSString *entryName = name;
        if (mode == 1) entryName = [NSString stringWithFormat:@"%@ [cpu]", name];
        if (mode == 2) entryName = [NSString stringWithFormat:@"%@ [gpu]", name];
        VNRequest *request = factory();
        if (mode > 0) {
            if (!supported) {
                printf("vision %s = skipped (devices not exposed)\n", entryName.UTF8String);
                continue;
            }
            id<MLComputeDeviceProtocol> forced = mode == 1 ? cpuDevice : gpuDevice;
            if (!forced) {
                printf("vision %s = unavailable (no %s device)\n", entryName.UTF8String, mode == 1 ? "cpu" : "gpu");
                continue;
            }
            // The API only allows a forced device where every compute stage lists it; say so instead of
            // performing a request Vision would reject at run time.
            Class forcedClass = mode == 1 ? [MLCPUComputeDevice class] : [MLGPUComputeDevice class];
            VNComputeStage unsupportedStage = nil;
            for (VNComputeStage stage in supported) {
                BOOL listed = NO;
                for (id<MLComputeDeviceProtocol> device in supported[stage])
                    if ([device isKindOfClass:forcedClass]) { listed = YES; break; }
                if (!listed) { unsupportedStage = stage; break; }
            }
            if (unsupportedStage) {
                printf("vision %s = unavailable (%s not supported on stage %s)\n", entryName.UTF8String,
                       mode == 1 ? "cpu" : "gpu", unsupportedStage.UTF8String);
                continue;
            }
            for (VNComputeStage stage in supported) [request setComputeDevice:forced forComputeStage:stage];
        }
        NSError *error = nil;
        VNImageRequestHandler *warmHandler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
        const uint64_t warmStart = mach_absolute_time();
        BOOL warmOK = [warmHandler performRequests:@[request] error:&error];
        double first = seconds_between(warmStart, mach_absolute_time());
        if (!warmOK) {
            printf("vision %s = fails, error = %s %ld: %s\n", entryName.UTF8String,
                   error.domain.UTF8String ?: "unknown", (long)error.code,
                   error.localizedDescription.UTF8String ?: "unknown");
            continue;
        }
        NSMutableArray<NSNumber *> *latencies = [NSMutableArray array];
        VNRequest *lastRequest = request;
        BOOL allOK = YES;
        for (NSInteger i = 0; i < runs; i++) {
            VNRequest *runRequest = factory();
            if (mode > 0) {
                for (VNComputeStage stage in supported)
                    [runRequest setComputeDevice:mode == 1 ? cpuDevice : gpuDevice forComputeStage:stage];
            }
            NSError *runError = nil;
            VNImageRequestHandler *runHandler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
            const uint64_t start = mach_absolute_time();
            if (![runHandler performRequests:@[runRequest] error:&runError]) {
                printf("vision %s = fails, error = %s %ld: %s\n", entryName.UTF8String,
                       runError.domain.UTF8String ?: "unknown", (long)runError.code,
                       runError.localizedDescription.UTF8String ?: "unknown");
                allOK = NO;
                break;
            }
            lastRequest = runRequest;
            [latencies addObject:@(seconds_between(start, mach_absolute_time()))];
        }
        if (!allOK) continue;
        double maxLatency = 0.0;
        for (NSNumber *latency in latencies)
            if (latency.doubleValue > maxLatency) maxLatency = latency.doubleValue;
        NSString *countPart =
            mode == 0 ? [NSString stringWithFormat:@", %@", summary(lastRequest)] : @"";
        printf("vision %s = works%s, first = %.1f ms, median = %.1f ms, max = %.1f ms, runs = %ld\n",
               entryName.UTF8String, countPart.UTF8String, first * 1000.0,
               medianOf(latencies) * 1000.0, maxLatency * 1000.0, (long)runs);
        if (mode == 0 && afterDefault) afterDefault(lastRequest);
    }
}

static void runVisionMode(NSString *imagePath, NSInteger runs) {
    NSArray<id<MLComputeDeviceProtocol>> *devices = MLAllComputeDevices();
    printComputeDevices(devices);
    CGImageRef image = NULL;
    size_t width = 0, height = 0;
    if (imagePath) {
        image = loadVisionImage(imagePath, &width, &height);
        if (!image) {
            fprintf(stderr, "npu-coreml-probe: cannot read image %s\n", imagePath.UTF8String);
            printf("image = %s (load failed)\n", imagePath.UTF8String);
            return;
        }
        printf("image = %s %zux%zu\n", imagePath.UTF8String, width, height);
    } else {
        image = synthesizeVisionImage(&width, &height);
        if (!image) {
            fprintf(stderr, "npu-coreml-probe: image synthesis failed\n");
            printf("image = synthetic (creation failed)\n");
            return;
        }
        printf("image = synthetic %zux%zu (3 text lines + 1 solid disc)\n", width, height);
    }
    runVisionRequest(@"foreground-mask", ^{ return [[VNGenerateForegroundInstanceMaskRequest alloc] init]; },
                     image, devices, runs, foregroundMaskSummary, NULL);
    runVisionRequest(@"text-accurate",
                     ^{
                         VNRecognizeTextRequest *request = [[VNRecognizeTextRequest alloc] init];
                         request.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
                         return request;
                     },
                     image, devices, runs, textSummary, textAccurateStrings);
    runVisionRequest(@"text-fast",
                     ^{
                         VNRecognizeTextRequest *request = [[VNRecognizeTextRequest alloc] init];
                         request.recognitionLevel = VNRequestTextRecognitionLevelFast;
                         return request;
                     },
                     image, devices, runs, textSummary, textFastStrings);
    runVisionRequest(@"classify", ^{ return [[VNClassifyImageRequest alloc] init]; },
                     image, devices, runs, classifySummary, NULL);
    runVisionRequest(@"person-balanced",
                     ^{
                         VNGeneratePersonSegmentationRequest *request =
                             [[VNGeneratePersonSegmentationRequest alloc] init];
                         request.qualityLevel = VNGeneratePersonSegmentationRequestQualityLevelBalanced;
                         return request;
                     },
                     image, devices, runs, personSummary, NULL);
    if (!imagePath)
        printf("vision person-balanced note = no person in input: mask content not judged\n");
    runVisionRequest(@"person-accurate",
                     ^{
                         VNGeneratePersonSegmentationRequest *request =
                             [[VNGeneratePersonSegmentationRequest alloc] init];
                         request.qualityLevel = VNGeneratePersonSegmentationRequestQualityLevelAccurate;
                         return request;
                     },
                     image, devices, runs, personSummary, NULL);
    if (!imagePath)
        printf("vision person-accurate note = no person in input: mask content not judged\n");
    CGImageRelease(image);
}

// ---- --mps-device mode (REA 2026-12-16 read set steps 1+2: the MPS device gates on the installed
// device; the host's Apple GPU answers as the control, the pad's NAMDirectDevice is the subject) ----

// Guarded queries for selectors that may not exist on the device (private SPI on some devices):
// never crash, answer "unavailable" instead.
static BOOL queryBoolAnswer(id obj, SEL sel, BOOL *out) {
    if (![obj respondsToSelector:sel]) return NO;
    *out = ((BOOL (*)(id, SEL))objc_msgSend)(obj, sel);
    return YES;
}

static BOOL queryUnsignedAnswer(id obj, SEL sel, NSUInteger *out) {
    if (![obj respondsToSelector:sel]) return NO;
    *out = ((NSUInteger (*)(id, SEL))objc_msgSend)(obj, sel);
    return YES;
}

// MTLReportFailureTypeEnabled (REA section 4) gates MPS's nil-return diagnostics. There is no public
// setter for it - the symbol is private (the dlsym below only checks that it is visible in this
// process). The one public lever is MTL_DEBUG_LAYER, the Metal API validation layer, but it wraps the
// device (class becomes MTLDebugDevice) and hides private selectors like gpuCoreCount, which would
// distort the very device-gate readings this mode exists to take. So the probe does NOT force it on:
// it reports the ambient state and leaves the opt-in (MTL_DEBUG_LAYER=1) to the caller, who wants the
// failure reason printed at the cost of a wrapped device.
static void reportFailureReporting(void) {
    const char *layer = getenv("MTL_DEBUG_LAYER");
    if (layer)
        printf("mps failure reporting = MTL_DEBUG_LAYER=%s (set in the environment; 1 wraps the device)\n", layer);
    else
        printf("mps failure reporting = MTL_DEBUG_LAYER not set (validation off; no public setter for MTLReportFailureTypeEnabled)\n");
    printf("mps MTLReportFailureTypeEnabled symbol = %s\n",
           dlsym(RTLD_DEFAULT, "MTLReportFailureTypeEnabled") ? "present" : "absent");
}

// The tiny 1x1 convolution data source: the modern initWithDevice:weights: path is the one Espresso
// itself takes (REA section 2, island 0x1a0002280). One input channel, one output channel, floats.
@interface ProbeConvDataSource : NSObject <MPSCNNConvolutionDataSource>
@end

@implementation ProbeConvDataSource {
    MPSCNNConvolutionDescriptor *_descriptor;
    float _weights[1];
    float _bias[1];
}

- (instancetype)init {
    if ((self = [super init])) {
        _descriptor = [[MPSCNNConvolutionDescriptor alloc] init];
        _descriptor.kernelWidth = 1;
        _descriptor.kernelHeight = 1;
        _descriptor.inputFeatureChannels = 1;
        _descriptor.outputFeatureChannels = 1;
        _descriptor.strideInPixelsX = 1;
        _descriptor.strideInPixelsY = 1;
        _weights[0] = 0.5f;
        _bias[0] = 0.0f;
    }
    return self;
}

- (MPSDataType)dataType { return MPSDataTypeFloat32; }
- (MPSCNNConvolutionDescriptor *)descriptor { return _descriptor; }
- (void *)weights { return _weights; }
- (float *)biasTerms { return _bias; }
- (BOOL)load { return YES; }
- (void)purge {}
- (NSString *)label { return @"mps-device-probe"; }
- (id)copyWithZone:(NSZone *)zone { return self; }

@end

// The 17 private supports* SPIs, in the capture's query order (05-log-stream.txt:101-117).
static const char *kPrivateSupportSelectors[] = {
    "supportsArrayOfTextures",
    "supportsQuadShufflesAndBroadcast",
    "supportsSIMDShufflesAndBroadcast",
    "supportsReadWriteTextureArgumentsTier2",
    "supportsNorm16BCubicFiltering",
    "supportsFloat16BCubicFiltering",
    "supportsCommandBufferJump",
    "supportsWritableArrayOfTextures",
    "supportsAtomicWaitNotify",
    "supportsSIMDGroupParallelForwardProgress",
    "supportsPackUnpackSmallInteger",
    "supportsFP8",
    "supportsAtomicFloat",
    "supportsConditionalLoadStore",
    "supportsMXU",
    "supportsComputeCompressedTextureWrite",
    "supportsTextureMultifetch",
};

static void runMpsDeviceMode(void) {
    reportFailureReporting();
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
        printf("mps device = none (MTLCreateSystemDefaultDevice returned nil)\n");
        return;
    }
    printf("mps class = %s\n", NSStringFromClass([dev class]).UTF8String);
    printf("mps MPSSupportsMTLDevice = %s\n", MPSSupportsMTLDevice(dev) ? "1" : "0");
    const long long families[] = {1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 1010, 1011,
                                  3001, 3002, 3003, 5001};
    for (size_t i = 0; i < sizeof families / sizeof families[0]; i++)
        printf("mps supportsFamily[%lld] = %s\n", families[i],
               [dev supportsFamily:(MTLGPUFamily)families[i]] ? "1" : "0");
    NSUInteger value = 0;
    if (queryUnsignedAnswer(dev, NSSelectorFromString(@"gpuCoreCount"), &value)) {
        printf("mps gpuCoreCount responds = 1\n");
        printf("mps gpuCoreCount = %lu\n", (unsigned long)value);
    } else {
        printf("mps gpuCoreCount responds = 0\n");
        printf("mps gpuCoreCount = unavailable (no selector)\n");
    }
    const char *limits[] = {"maxComputeThreadgroupMemory", "maxTextureLayers", "maxThreadgroupMemoryLength"};
    for (size_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        value = 0;
        if (queryUnsignedAnswer(dev, NSSelectorFromString([NSString stringWithUTF8String:limits[i]]), &value))
            printf("mps %s = %lu\n", limits[i], (unsigned long)value);
        else
            printf("mps %s = unavailable (no selector)\n", limits[i]);
    }
    printf("mps name = %s\n", dev.name.UTF8String ?: "<nil>");
    BOOL lowPower = NO;
    if (queryBoolAnswer(dev, NSSelectorFromString(@"isLowPower"), &lowPower))
        printf("mps isLowPower = %s\n", lowPower ? "1" : "0");
    else
        printf("mps isLowPower = unavailable (no selector)\n");
    for (size_t i = 0; i < sizeof kPrivateSupportSelectors / sizeof kPrivateSupportSelectors[0]; i++) {
        const char *name = kPrivateSupportSelectors[i];
        BOOL answer = NO;
        if (queryBoolAnswer(dev, NSSelectorFromString([NSString stringWithUTF8String:name]), &answer))
            printf("mps %s = responds=1, value=%s\n", name, answer ? "1" : "0");
        else
            printf("mps %s = responds=0, value=unavailable\n", name);
    }
    MPSMatrixMultiplication *multiplication = nil;
    @try {
        multiplication = [[MPSMatrixMultiplication alloc]
            initWithDevice:dev transposeLeft:NO transposeRight:NO resultRows:4 resultColumns:4
            interiorColumns:4 alpha:1.0 beta:0.0];
        printf("mps MPSMatrixMultiplication = %s\n", multiplication ? "non-nil" : "nil");
    } @catch (NSException *exception) {
        printf("mps MPSMatrixMultiplication = exception (%s)\n", exception.name.UTF8String);
    }
    MPSCNNConvolution *convolution = nil;
    @try {
        convolution = [[MPSCNNConvolution alloc] initWithDevice:dev weights:[[ProbeConvDataSource alloc] init]];
        printf("mps MPSCNNConvolution = %s\n", convolution ? "non-nil" : "nil");
    } @catch (NSException *exception) {
        printf("mps MPSCNNConvolution = exception (%s)\n", exception.name.UTF8String);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        NSString *modelPath = nil;
        NSInteger predictions = 500;
        NSInteger roundTrips = 1000;
        BOOL visionMode = NO;
        BOOL mpsDeviceMode = NO;
        NSString *imagePath = nil;
        NSInteger visionRuns = 5;
        for (int i = 1; i < argc; i++) {
            NSString *arg = [NSString stringWithUTF8String:argv[i]];
            if ([arg isEqualToString:@"vision"]) visionMode = YES;
            else if ([arg isEqualToString:@"--mps-device"]) mpsDeviceMode = YES;
            else if ([arg isEqualToString:@"--image"] && i + 1 < argc) imagePath = [NSString stringWithUTF8String:argv[++i]];
            else if ([arg isEqualToString:@"--vision-runs"] && i + 1 < argc)
                visionRuns = [[NSString stringWithUTF8String:argv[++i]] integerValue];
            else if ([arg isEqualToString:@"--model"] && i + 1 < argc) modelPath = [NSString stringWithUTF8String:argv[++i]];
            else if ([arg isEqualToString:@"--predictions"] && i + 1 < argc)
                predictions = [[NSString stringWithUTF8String:argv[++i]] integerValue];
            else if ([arg isEqualToString:@"--htp-roundtrips"] && i + 1 < argc)
                roundTrips = [[NSString stringWithUTF8String:argv[++i]] integerValue];
            else {
                fprintf(stderr,
                        "usage: npu-coreml-probe [--model PATH.mlmodelc] [--predictions N] [--htp-roundtrips N]\n"
                        "       npu-coreml-probe vision [--image PATH] [--vision-runs N]\n"
                        "       npu-coreml-probe --mps-device\n");
                return 64;
            }
        }
        if (predictions < 1) predictions = 1;
        if (roundTrips < 1) roundTrips = 1;
        if (visionRuns < 1) visionRuns = 1;
        if (mpsDeviceMode) {
            if (modelPath || imagePath)
                fprintf(stderr, "npu-coreml-probe: --model/--image do not apply to --mps-device mode\n");
            runMpsDeviceMode();
        } else if (visionMode) {
            runVisionMode(imagePath, visionRuns);
        } else {
            if (imagePath) fprintf(stderr, "npu-coreml-probe: --image applies to vision mode only\n");
            NSArray<id<MLComputeDeviceProtocol>> *devices = MLAllComputeDevices();
            printComputeDevices(devices);
            if (modelPath) {
                NSURL *modelURL = [NSURL fileURLWithPath:modelPath isDirectory:YES];
                printPlanSupport(modelURL, devices);
                timePredictions(modelURL, MLComputeUnitsCPUOnly, predictions);
                timePredictions(modelURL, MLComputeUnitsCPUAndGPU, predictions);
            }
            printFastrpcReady();
            printFastrpcState();
            runHtpRoundTrips(roundTrips);
        }
    }
    return 0;
}