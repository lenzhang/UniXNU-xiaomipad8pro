// SPDX-License-Identifier: MIT
// Local case process. The parent measures this PID and checks its complete JSON result.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#import <IOSurface/IOSurface.h>
#import <Vision/Vision.h>
#import <CoreML/CoreML.h>
#import <CoreImage/CoreImage.h>
#include <algorithm>
#include <vector>
#include <unistd.h>

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;

static void emit(NSDictionary *result) {
    NSData *data = [NSJSONSerialization dataWithJSONObject:result options:0 error:nil];
    fwrite(data.bytes,1,data.length,stdout);
}

[[noreturn]] static void fail(NSString *status, NSString *msg) {
    emit(@{@"status":status, @"error":msg ?: @"framework error"});
    exit(1);
}

static id<MTLBuffer> buffer(NSUInteger size) {
    auto b = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
    if (!b) fail(@"error", @"buffer allocation");
    memset(b.contents, 0xa5, size);
    return b;
}

static std::vector<float> floats(NSArray *a) {
    std::vector<float> v;
    for (NSNumber *n in a) v.push_back(n.floatValue);
    return v;
}

static id<MTLBuffer> floatsBuffer(const std::vector<float>& v, size_t extra=0) {
    auto b = buffer(v.size()*4+extra);
    memcpy(b.contents, v.data(), v.size()*4);
    return b;
}

template<class T> static NSArray *numbers(const T *p, size_t n) {
    auto a = [NSMutableArray arrayWithCapacity:n];
    for (size_t i=0; i<n; ++i) {
        if (!std::isfinite(double(p[i]))) fail(@"mismatch", @"nonfinite output");
        [a addObject:@(double(p[i]))];
    }
    return a;
}

static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status!=MTLCommandBufferStatusCompleted) fail(@"submission", cb.error.localizedDescription);
}

#include "metal.inc"

static NSDictionary *topk(NSArray *x) {
    auto matrix = [](id<MTLBuffer> b, NSUInteger n, MPSDataType type) {
        auto format = [MPSMatrixDescriptor matrixDescriptorWithRows:1 columns:n rowBytes:b.length dataType:type];
        return [[MPSMatrix alloc] initWithBuffer:b descriptor:format];
    };
    auto indices=buffer(16), values=buffer(16);
    auto kernel = [[MPSMatrixFindTopK alloc] initWithDevice:device numberOfTopKValues:3];
    kernel.sourceRows=1;
    kernel.sourceColumns=x.count;
    auto cb=[queue commandBuffer];
    [kernel encodeToCommandBuffer:cb inputMatrix:matrix(floatsBuffer(floats(x)), x.count, MPSDataTypeFloat32)
         resultIndexMatrix:matrix(indices,3,MPSDataTypeUInt32) resultValueMatrix:matrix(values,3,MPSDataTypeFloat32)];
    finish(cb);
    return @{@"out":numbers((float *)values.contents,3), @"indices":numbers((uint32_t *)indices.contents,3)};
}

static NSDictionary *graph(NSString *op, NSArray *values) {
    auto g=[MPSGraph new];
    auto x=[g placeholderWithShape:@[@8] dataType:MPSDataTypeFloat32 name:@"x"];
    auto feed=[[MPSGraphTensorData alloc] initWithMTLBuffer:floatsBuffer(floats(values))
                                         shape:@[@8] dataType:MPSDataTypeFloat32];
    NSArray *targets;
    if ([op isEqual:@"sort"]) {
        targets=@[[g sortWithTensor:x axis:0 descending:NO name:nil],
                  [g argSortWithTensor:x axis:0 descending:NO name:nil]];
    } else if ([op isEqual:@"topk"]) {
        targets=[g topKWithSourceTensor:x k:3 name:nil];
    } else {
        auto base=(float *)calloc(1,getpagesize());
        if (!base) fail(@"error", @"literal allocation");
        std::fill_n(base+1,8,3.f);
        auto data=[[NSData alloc] initWithBytesNoCopy:base+1 length:32 deallocator:^(void *, NSUInteger) {free(base);}];
        auto three=[g constantWithData:data shape:@[@8] dataType:MPSDataTypeFloat32];
        auto y=[g additionWithPrimaryTensor:x secondaryTensor:three name:nil];
        targets=@[[op isEqual:@"literal"] ? y : [g squareWithTensor:y name:nil]];
    }
    auto result=[g runWithMTLCommandQueue:queue feeds:@{x:feed} targetTensors:targets targetOperations:nil];
    float y[8]; int32_t indices[8];
    memset(y,0xa5,sizeof(y)); memset(indices,0xa5,sizeof(indices));
    NSUInteger n=[op isEqual:@"topk"]?3:8;
    auto read = [&](NSUInteger i, void *dest) {
        auto a=[result[targets[i]] mpsndarray];
        if (a.numberOfDimensions!=1 || [a lengthOfDimension:0]!=n || a.dataTypeSize!=4)
            fail(@"mismatch", @"unexpected graph output shape or width");
        [a readBytes:dest strideBytes:nullptr];
    };
    read(0,y);
    if (targets.count==1) return @{@"out":numbers(y,n)};
    read(1,indices);
    return @{@"out":numbers(y,n), @"indices":numbers(indices,n)};
}

static NSDictionary *invert(bool gpu) {
    uint8_t pixels[]={0,128,255,255, 255,0,64,255};
    auto image=[CIImage imageWithBitmapData:[NSData dataWithBytes:pixels length:8] bytesPerRow:8
                        size:CGSizeMake(2,1) format:kCIFormatRGBA8 colorSpace:nullptr];
    auto options=@{kCIContextWorkingColorSpace:NSNull.null, kCIContextUseSoftwareRenderer:@(!gpu)};
    auto context=gpu?[CIContext contextWithMTLDevice:device options:options]:[CIContext contextWithOptions:options];
    memset(pixels,0xa5,8);
    [context render:[image imageByApplyingFilter:@"CIColorInvert"] toBitmap:pixels rowBytes:8
                     bounds:image.extent format:kCIFormatRGBA8 colorSpace:nullptr];
    return @{@"out":numbers(pixels,8)};
}

static NSDictionary *affine(NSDictionary *plan, NSArray *x, bool gpu) {
    auto config=[MLModelConfiguration new];
    config.computeUnits=gpu?MLComputeUnitsCPUAndGPU:MLComputeUnitsCPUOnly;
    if (gpu) config.preferredMetalDevice=device;
    NSError *err=nil;
    auto model=[MLModel modelWithContentsOfURL:[NSURL fileURLWithPath:plan[@"affine"]] configuration:config error:&err];
    if (!model) fail(@"compile",err.localizedDescription);
    auto spec=model.modelDescription.inputDescriptionsByName[@"x"].multiArrayConstraint;
    auto a=[[MLMultiArray alloc] initWithShape:spec.shape dataType:spec.dataType error:&err];
    if (!a || a.count!=8) fail(@"missing", @"expected affine x[8]");
    for (int i=0;i<8;i++) a[i]=x[i];
    auto in=[[MLDictionaryFeatureProvider alloc] initWithDictionary:@{@"x":a} error:&err];
    auto result=[model predictionFromFeatures:in error:&err];
    auto z=[result featureValueForName:@"y"].multiArrayValue;
    if (!z || z.count!=8) fail(@"error",err.localizedDescription);
    auto out=[NSMutableArray new];
    for (int i=0;i<8;i++) [out addObject:z[i]];
    return @{@"out":out};
}

static NSDictionary *mask(CVPixelBufferRef p, bool instances) {
    if (!p || CVPixelBufferLockBaseAddress(p,kCVPixelBufferLock_ReadOnly)) fail(@"error", @"mask lock");
    auto w=CVPixelBufferGetWidth(p), h=CVPixelBufferGetHeight(p);
    auto format=CVPixelBufferGetPixelFormatType(p);
    auto pixels=[NSMutableArray arrayWithCapacity:w*h];
    for (size_t r=0;r<h;r++) {
        auto row=(uint8_t *)CVPixelBufferGetBaseAddress(p)+r*CVPixelBufferGetBytesPerRow(p);
        for (size_t j=0;j<w;j++) {
            double v;
            if (format==kCVPixelFormatType_OneComponent32Float) v=((float *)row)[j];
            else if (format==kCVPixelFormatType_OneComponent16Half) v=((__fp16 *)row)[j];
            else if (format==kCVPixelFormatType_OneComponent8) v=instances?row[j]:row[j]/255.;
            else fail(@"error", @"unknown output pixel representation");
            if (!std::isfinite(v)) fail(@"mismatch", @"nonfinite mask");
            [pixels addObject:@(v)];
        }
    }
    CVPixelBufferUnlockBaseAddress(p,kCVPixelBufferLock_ReadOnly);
    return @{@"pixels":pixels, @"shape":@[@(w),@(h)], @"format":@[@(format)]};
}

static NSDictionary *vision(NSString *op, NSString *path, bool gpu) {
    NSDictionary *classes=@{@"face":VNDetectFaceRectanglesRequest.class,
        @"animals":VNRecognizeAnimalsRequest.class, @"human":VNDetectHumanRectanglesRequest.class,
        @"segmentation":VNGeneratePersonSegmentationRequest.class,
        @"saliency":VNGenerateObjectnessBasedSaliencyImageRequest.class,
        @"instances":VNGeneratePersonInstanceMaskRequest.class};
    VNRequest *request=[classes[op] new];
    NSError *err=nil;
    auto stages=[request supportedComputeStageDevicesAndReturnError:&err];
    if (!stages.count) fail(@"missing",err.localizedDescription);
    bool selected=false;
    for (VNComputeStage stage in stages) {
        for (id<MLComputeDeviceProtocol> candidate in stages[stage]) {
            if (gpu ? ([candidate isKindOfClass:MLGPUComputeDevice.class] &&
                       [(MLGPUComputeDevice *)candidate metalDevice].registryID==device.registryID)
                    : [candidate isKindOfClass:MLCPUComputeDevice.class]) {
                [request setComputeDevice:candidate forComputeStage:stage];
                selected=true;
                break;
            }
        }
    }
    if (!selected) fail(@"backend_mismatch", @"requested Vision compute device unavailable");
    auto handler=[[VNImageRequestHandler alloc] initWithURL:[NSURL fileURLWithPath:path] options:@{}];
    if (![handler performRequests:@[request] error:&err]) fail(@"error", err.localizedDescription);
    auto results=request.results;
    if (!results.count) fail(gpu?@"mismatch":@"missing", @"positive Vision control returned no observations");
    auto first=results.firstObject;
    if ([first isKindOfClass:VNInstanceMaskObservation.class])
        return mask(((VNInstanceMaskObservation *)first).instanceMask,true);
    if ([first isKindOfClass:VNPixelBufferObservation.class])
        return mask(((VNPixelBufferObservation *)first).pixelBuffer,false);
    auto scores=[NSMutableArray new], boxes=[NSMutableArray new], labels=[NSMutableArray new];
    for (VNDetectedObjectObservation *o in results) {
        CGRect b=o.boundingBox;
        [boxes addObjectsFromArray:@[@(b.origin.x),@(b.origin.y),@(b.size.width),@(b.size.height)]];
        [scores addObject:@(o.confidence)];
        if ([o isKindOfClass:VNRecognizedObjectObservation.class])
            for (VNClassificationObservation *a in ((VNRecognizedObjectObservation *)o).labels) {
                [labels addObject:a.identifier];
                [scores addObject:@(a.confidence)];
            }
    }
    NSMutableDictionary *out=[@{@"boxes":boxes, @"scores":scores, @"count":@[@(results.count)]} mutableCopy];
    if (labels.count) out[@"labels"]=labels;
    return out;
}

int main() {
    @autoreleasepool {
        @try {
            NSData *data=[NSFileHandle.fileHandleWithStandardInput readDataToEndOfFile];
            NSDictionary *spec=[NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            NSString *lib=spec[@"framework"], *op=spec[@"op"];
            NSDictionary *v=spec[@"inputs"], *plan=spec[@"plan"];
            bool gpu=[spec[@"backend"] isEqual:@"gpu"];
            if (gpu) {
                device=MTLCreateSystemDefaultDevice();
                if (!device) fail(@"missing", @"no Metal device");
                queue=[device newCommandQueue];
                if (!queue) fail(@"error", @"no Metal command queue");
            }
            NSDictionary *out;
            if ([lib isEqual:@"Vision"]) out=vision(op,plan[@"vision"][op],gpu);
            else if ([lib isEqual:@"CoreML"]) out=affine(plan,v[@"x"],gpu);
            else if ([lib isEqual:@"CI"]) out=invert(gpu);
            else if (!gpu) fail(@"backend_mismatch", @"Metal requires GPU");
            else if ([lib isEqual:@"MPSGraph"]) out=graph(op,v[@"x"]);
            else if ([lib isEqual:@"MPS"]) out=topk(v[@"x"]);
            else out=metal(op,v,plan);
            NSDictionary *classes=@{@"Vision":VNRequest.class, @"CI":CIContext.class,
                @"CoreML":MLModel.class, @"MPS":MPSMatrixFindTopK.class, @"MPSGraph":MPSGraph.class};
            NSBundle *bundle=classes[lib] ? [NSBundle bundleForClass:classes[lib]] :
                [NSBundle bundleWithIdentifier:@"com.apple.Metal"];
            emit(@{@"status":@"pass", @"outputs":out, @"selected":gpu?device.name:@"cpu",
                   @"version":bundle.infoDictionary[@"CFBundleVersion"] ?: @"unknown",
                   @"os":NSProcessInfo.processInfo.operatingSystemVersionString});
        } @catch (NSException *exception) {
            fail(@"error", exception.reason);
        }
    }
    return 0;
}
