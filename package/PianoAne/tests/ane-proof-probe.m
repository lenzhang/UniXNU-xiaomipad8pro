// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <CoreML/CoreML.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <math.h>
#include <objc/message.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int admission(void)
{
    void *gestalt = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW | RTLD_LOCAL);
    CFTypeRef (*copyAnswer)(CFStringRef) = gestalt ? dlsym(gestalt, "MGCopyAnswer") : NULL;
    if (!copyAnswer) {
        fprintf(stderr, "MGCopyAnswer unavailable\n");
        return 1;
    }
    CFTypeRef capability = copyAnswer(CFSTR("HasAppleNeuralEngine"));
    const char *answer = capability == kCFBooleanTrue ? "true" :
                         capability == kCFBooleanFalse ? "false" : "unavailable";
    printf("HasAppleNeuralEngine = %s\n", answer);
    if (capability) CFRelease(capability);

    CFTypeRef subtype = copyAnswer(CFSTR("AppleNeuralEngineSubtype"));
    int32_t value = 0;
    if (subtype && CFGetTypeID(subtype) == CFNumberGetTypeID() &&
        CFNumberGetValue(subtype, kCFNumberSInt32Type, &value)) {
        printf("AppleNeuralEngineSubtype = 0x%x (%d)\n", (unsigned)value, value);
    } else {
        printf("AppleNeuralEngineSubtype = unavailable\n");
    }
    if (subtype) CFRelease(subtype);
    dlclose(gestalt);

    NSArray<id<MLComputeDeviceProtocol>> *devices = MLAllComputeDevices();
    printf("Core ML devices = %lu\n", (unsigned long)devices.count);
    for (id device in devices) printf("device = %s\n", NSStringFromClass([device class]).UTF8String);

    Class info = NSClassFromString(@"_ANEDeviceInfo");
    SEL architecture = NSSelectorFromString(@"aneArchitectureType");
    if ([info respondsToSelector:architecture]) {
        NSString *arch = ((NSString *(*)(Class, SEL))objc_msgSend)(info, architecture);
        printf("ANE architecture = %s\n", arch.UTF8String ?: "unavailable");
    } else {
        printf("ANE architecture = unavailable\n");
    }
    return 0;
}

static int predict(NSString *path)
{
    NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
    NSError *error = nil;
    MLModelConfiguration *config = [[MLModelConfiguration alloc] init];
    printf("prediction pid = %d\n", getpid());
    printf("default compute units = %s\n", config.computeUnits == MLComputeUnitsAll ? "all" : "other");
    MLModel *model = [MLModel modelWithContentsOfURL:url configuration:config error:&error];
    if (!model) {
        fprintf(stderr, "model load failed: %s\n", error.localizedDescription.UTF8String ?: "unknown");
        return 1;
    }

    NSArray<NSNumber *> *shape = model.modelDescription.inputDescriptionsByName[@"in"].multiArrayConstraint.shape;
    if (!shape) {
        fprintf(stderr, "sample input feature is missing\n");
        return 1;
    }
    MLMultiArray *input = [[MLMultiArray alloc] initWithShape:shape dataType:MLMultiArrayDataTypeFloat32 error:&error];
    if (!input) {
        fprintf(stderr, "sample input allocation failed: %s\n", error.localizedDescription.UTF8String ?: "unknown");
        return 1;
    }
    for (NSInteger i = 0; i < input.count; ++i) input[i] = @0.5f;
    MLDictionaryFeatureProvider *features = [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{@"in": input} error:&error];
    if (!features) {
        fprintf(stderr, "sample features failed: %s\n", error.localizedDescription.UTF8String ?: "unknown");
        return 1;
    }

    // build-sample-model.py sets every weight to 0.05 and every bias to zero.
    const double expected = 0.025 * (double)input.count;
    const double tolerance = fmax(1e-4, fabs(expected) * 1e-3);
    double maxError = 0;
    for (unsigned run = 0; run < 3; ++run) {
        id<MLFeatureProvider> result = [model predictionFromFeatures:features error:&error];
        MLMultiArray *output = [result featureValueForName:@"out"].multiArrayValue;
        if (!output || output.count != input.count) {
            fprintf(stderr, "prediction %u failed or returned a different shape: %s\n",
                    run + 1, error.localizedDescription.UTF8String ?: "no matching output");
            return 1;
        }
        for (NSInteger i = 0; i < output.count; ++i) {
            const double actual = [output[i] doubleValue];
            if (!isfinite(actual)) {
                fprintf(stderr, "prediction %u returned a non-finite value\n", run + 1);
                return 1;
            }
            maxError = fmax(maxError, fabs(actual - expected));
        }
    }
    printf("predictions = 3, elements = %ld, expected = %.6g, max_abs_error = %.6g, tolerance = %.6g\n",
           (long)input.count, expected, maxError, tolerance);
    return maxError <= tolerance ? 0 : 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "admission")) return admission();
        if (argc == 3 && !strcmp(argv[1], "predict")) return predict([NSString stringWithUTF8String:argv[2]]);
        fprintf(stderr, "usage: ane-proof-probe admission | predict PATH.mlmodelc\n");
        return 64;
    }
}
