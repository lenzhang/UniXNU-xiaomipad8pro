// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <mutex>

@interface NSObject (AIRTrace)
- (dispatch_data_t)bitcodeData;
@end

static NSData *air(id<MTLFunction> function) {
    id object = function;
    if (![object respondsToSelector:@selector(bitcodeData)]) return nil;
    dispatch_data_t bits = [object bitcodeData];
    if (!bits) return nil;
    const void *bytes = nullptr;
    size_t size = 0;
    dispatch_data_t mapped = dispatch_data_create_map(bits, &bytes, &size);
    return mapped && size ? [NSData dataWithBytes:bytes length:size] : nil;
}

static void record(id<MTLFunction> function, bool icb, bool created, NSError *error,
                   MTLLinkedFunctions *linked = nil) {
    static std::mutex lock;
    static NSMutableSet<NSArray *> *seen = [NSMutableSet new];
    static unsigned serial = 0;
    NSString *name = function.name ?: @"<no function>";
    const char *output = getenv("GB71_AIR_OUT");
    NSArray *groups = @[(function ? @[function] : @[]), linked.functions ?: @[], linked.privateFunctions ?: @[]];
    NSMutableArray *modules = [NSMutableArray new];
    for (NSUInteger group = 0; group < groups.count; ++group) {
        for (id<MTLFunction> entry in groups[group]) {
            NSData *bits = output ? air(entry) : nil;
            [modules addObject:@[@(group), entry.name, bits ?: NSNull.null]];
        }
    }
    NSArray *key = @[name, @(icb), @(created), modules];
    std::lock_guard guard(lock);
    if ([seen containsObject:key]) return;
    [seen addObject:key];
    fprintf(stderr, "PIPELINE\t%s\t%d\t%s\t%s\n", name.UTF8String, icb,
            created ? "OK" : "REFUSED", error ? error.localizedDescription.UTF8String : "");
    for (NSArray *module in modules) {
        NSNumber *group = module[0];
        NSString *entryName = module[1];
        if (module[2] == NSNull.null) continue;
        NSData *bits = module[2];
        NSString *file = [NSString stringWithFormat:@"%05u-%@.air", serial++, entryName.lastPathComponent];
        NSString *path = [@(output) stringByAppendingPathComponent:file];
        if ([bits writeToFile:path atomically:YES])
            fprintf(stderr, "AIR\t%s\t%lu\t%s\n", name.UTF8String, group.unsignedIntegerValue, file.UTF8String);
        else
            fprintf(stderr, "CAPTURE ERROR %s\n", path.UTF8String);
    }
}

extern "C" void gb71_trace_device(id<MTLDevice> device) {
    if (!device) return;
    static std::mutex lock;
    static NSMutableSet<Class> *observed = [NSMutableSet new];
    std::lock_guard guard(lock);
    Class cls = object_getClass(device);
    if ([observed containsObject:cls]) return;
    [observed addObject:cls];
    fprintf(stderr, "TRACE DEVICE %s\n", class_getName(cls));
    SEL descriptor = @selector(newComputePipelineStateWithDescriptor:options:reflection:error:);
    if (Method method = class_getInstanceMethod(cls, descriptor)) {
        using Call = id (*)(id, SEL, MTLComputePipelineDescriptor *, MTLPipelineOption,
                            MTLComputePipelineReflection **, NSError **);
        Call call = reinterpret_cast<Call>(method_getImplementation(method));
        IMP hook = imp_implementationWithBlock(^id(id self, MTLComputePipelineDescriptor *desc,
                                                   MTLPipelineOption options,
                                                   MTLComputePipelineReflection **reflection, NSError **error) {
            NSError *__autoreleasing inner = nil;
            id state = call(self, descriptor, desc, options, reflection, error ?: &inner);
            record(desc.computeFunction, desc.supportIndirectCommandBuffers, state != nil, error ? *error : inner, desc.linkedFunctions);
            return state;
        });
        class_replaceMethod(cls, descriptor, hook, method_getTypeEncoding(method));
    }
    SEL plain = @selector(newComputePipelineStateWithFunction:options:reflection:error:);
    if (Method method = class_getInstanceMethod(cls, plain)) {
        using Call = id (*)(id, SEL, id<MTLFunction>, MTLPipelineOption,
                            MTLComputePipelineReflection **, NSError **);
        Call call = reinterpret_cast<Call>(method_getImplementation(method));
        IMP hook = imp_implementationWithBlock(^id(id self, id<MTLFunction> function,
                                                   MTLPipelineOption options,
                                                   MTLComputePipelineReflection **reflection, NSError **error) {
            NSError *__autoreleasing inner = nil;
            id state = call(self, plain, function, options, reflection, error ?: &inner);
            record(function, false, state != nil, error ? *error : inner);
            return state;
        });
        class_replaceMethod(cls, plain, hook, method_getTypeEncoding(method));
    }
    SEL simple = @selector(newComputePipelineStateWithFunction:error:);
    if (Method method = class_getInstanceMethod(cls, simple)) {
        using Call = id (*)(id, SEL, id<MTLFunction>, NSError **);
        Call call = reinterpret_cast<Call>(method_getImplementation(method));
        IMP hook = imp_implementationWithBlock(^id(id self, id<MTLFunction> function, NSError **error) {
            NSError *__autoreleasing inner = nil;
            id state = call(self, simple, function, error ?: &inner);
            record(function, false, state != nil, error ? *error : inner);
            return state;
        });
        class_replaceMethod(cls, simple, hook, method_getTypeEncoding(method));
    }
}

#ifndef GB71_NO_INTERPOSE
__attribute__((ns_returns_retained))
static NSArray<id<MTLDevice>> *trace_all_devices() {
    NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
    for (id<MTLDevice> device in devices) gb71_trace_device(device);
    return devices;
}

static id<MTLDevice> trace_default_device() {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    gb71_trace_device(device);
    return device;
}

#define INTERPOSE(replacement, target) \
    __attribute__((used, section("__DATA,__interpose"))) static const struct { \
        decltype(&replacement) replacementFn; decltype(&target) targetFn; \
    } interpose_##target = {&replacement, &target}

INTERPOSE(trace_all_devices, MTLCopyAllDevices);
INTERPOSE(trace_default_device, MTLCreateSystemDefaultDevice);
#endif
