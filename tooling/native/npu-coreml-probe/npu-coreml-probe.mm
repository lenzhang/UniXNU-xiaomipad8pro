// SPDX-License-Identifier: GPL-2.0-or-later
// npu-coreml-probe: the D1 probe of the NPU lane (REA 2026-12-16, private/host-checks/20261216-npu-coreml).
// One binary, one stable line per fact, in this order:
//   compute devices = cpu, gpu            the MLAllComputeDevices() list (the REA's root-cause branch:
//                                         "cpu, gpu" = the ANE registry is empty for our identity;
//                                         a neural-engine entry = the other branch, present-but-unopenable)
//   dense op = <name> (<type>)            the first conv/matmul layer of the model (MLComputePlan structure)
//   dense op support[<dev>] = ...         per device: whether the plan says the device can run that op
//   dense op preferred = <dev>            the plan's preferred device for it
//   cpu inferences/s = X                  N timed predictions, computeUnits .cpuOnly
//   gpu inferences/s = Y                  N timed predictions, computeUnits .cpuAndGPU
//   fastrpc state = <text>                machdep.piano_fastrpc_state (absent when the sysctl does not exist)
//   htp roundtrip/s = Z                   N timed calculator_add round trips over the PianoFastrpc user
//                                         client (the B3 gate's skel; a round trip, not an inference)
//   htp = not available (<reason>)        when the driver or the module open fails; no rate is invented
//
// Usage: npu-coreml-probe [--model PATH.mlmodelc] [--predictions N] [--htp-roundtrips N]
//   --model           a compiled Core ML model directory; omit it to print only the device and sysctl lines
//   --predictions     predictions per compute-unit run (default 500)
//   --htp-roundtrips  calculator round trips (default 1000)
// Built by build.sh (arm64e, host SDK); the FastRPC port's C sources compile in beside this file, so the
// probe carries no dylib dependency. The binary, the model and the compiled model are never committed.
#import <Foundation/Foundation.h>
#import <CoreML/CoreML.h>
#include <remote.h>
#include <AEEStdErr.h>
#include <cdsprpc_darwin.h>
#include <hello_module.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <mach/mach_time.h>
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

static void printFastrpcState(void) {
    char text[1024];
    size_t size = sizeof text;
    if (sysctlbyname("machdep.piano_fastrpc_state", text, &size, NULL, 0) == 0) {
        text[size ? size - 1 : 0] = 0;
        printf("fastrpc state = %s\n", text);
    } else {
        printf("fastrpc state = %s\n", errno == ENOENT ? "absent" : "unreadable");
        if (errno != ENOENT) fprintf(stderr, "npu-coreml-probe: sysctl read failed: errno %d\n", errno);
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

int main(int argc, char **argv) {
    @autoreleasepool {
        NSString *modelPath = nil;
        NSInteger predictions = 500;
        NSInteger roundTrips = 1000;
        for (int i = 1; i < argc; i++) {
            NSString *arg = [NSString stringWithUTF8String:argv[i]];
            if ([arg isEqualToString:@"--model"] && i + 1 < argc) modelPath = [NSString stringWithUTF8String:argv[++i]];
            else if ([arg isEqualToString:@"--predictions"] && i + 1 < argc)
                predictions = [[NSString stringWithUTF8String:argv[++i]] integerValue];
            else if ([arg isEqualToString:@"--htp-roundtrips"] && i + 1 < argc)
                roundTrips = [[NSString stringWithUTF8String:argv[++i]] integerValue];
            else {
                fprintf(stderr, "usage: npu-coreml-probe [--model PATH.mlmodelc] [--predictions N] [--htp-roundtrips N]\n");
                return 64;
            }
        }
        if (predictions < 1) predictions = 1;
        if (roundTrips < 1) roundTrips = 1;
        NSArray<id<MLComputeDeviceProtocol>> *devices = MLAllComputeDevices();
        printComputeDevices(devices);
        if (modelPath) {
            NSURL *modelURL = [NSURL fileURLWithPath:modelPath isDirectory:YES];
            printPlanSupport(modelURL, devices);
            timePredictions(modelURL, MLComputeUnitsCPUOnly, predictions);
            timePredictions(modelURL, MLComputeUnitsCPUAndGPU, predictions);
        }
        printFastrpcState();
        runHtpRoundTrips(roundTrips);
    }
    return 0;
}