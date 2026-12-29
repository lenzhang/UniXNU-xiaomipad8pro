// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only. Read a synthetic compiled Core ML model and a packed float32
// input. Export each named intermediate in logical (not storage) order.
#import <CoreML/CoreML.h>
#import <Foundation/Foundation.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 4) return 2;
        NSError *error = nil;
        MLModelConfiguration *config = [MLModelConfiguration new];
        config.computeUnits = MLComputeUnitsCPUOnly;
        NSURL *url = [NSURL fileURLWithPath:@(argv[1])];
        MLModel *model = [MLModel modelWithContentsOfURL:url configuration:config error:&error];
        NSArray *shape = model.modelDescription.inputDescriptionsByName[@"x"].multiArrayConstraint.shape;
        MLMultiArray *a = shape ? [[MLMultiArray alloc] initWithShape:shape dataType:MLMultiArrayDataTypeFloat32 error:&error] : nil;
        NSData *data = [NSData dataWithContentsOfFile:@(argv[2])];
        if (!a || !data || data.length != a.count * sizeof(float)) {
            fprintf(stderr, "model or input: %s\n", error.localizedDescription.UTF8String ?: "size mismatch");
            return 1;
        }
        const float *values = data.bytes;
        for (NSInteger i = 0; i < a.count; i++) a[i] = @(values[i]);
        MLDictionaryFeatureProvider *in = [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{@"x": a} error:&error];
        id<MLFeatureProvider> out = in ? [model predictionFromFeatures:in error:&error] : nil;
        for (int arg = 3; arg < argc; arg++) {
            MLMultiArray *t = [out featureValueForName:@(argv[arg])].multiArrayValue;
            if (!t) {
                fprintf(stderr, "%s: %s\n", argv[arg], error.localizedDescription.UTF8String ?: "missing output");
                return 1;
            }
            printf("%s %s\n", argv[arg], [t.shape componentsJoinedByString:@","].UTF8String);
            NSMutableData *buf = [NSMutableData dataWithLength:t.count * sizeof(float)];
            float *p = buf.mutableBytes;
            for (NSInteger i = 0; i < t.count; i++) p[i] = t[i].floatValue;
            if (![buf writeToFile:[@(argv[2]) stringByAppendingPathExtension:@(argv[arg])] atomically:NO]) return 1;
        }
    }
    return 0;
}
