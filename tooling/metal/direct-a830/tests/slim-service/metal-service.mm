// SPDX-License-Identifier: MIT
// Metal's compiler service without the service: loaded into a test process (linked, or DYLD_INSERT_LIBRARIES), it answers
// both kinds of request the Direct driver makes; the driver reaches no real one, while Metal's own reference device can.
//   - An MTLCompiler made for the Direct plugin (libpiano_a830_compiler.dylib) is a stand-in that calls the plugin here and
//     keeps replies as Metal's cache does. With DIRECT_SERVICE_CACHE=DIRECTORY they outlive the process, as Metal's do; with
//     DIRECT_SERVICE_DIES=1 every compile that is not in the cache fails.
//   - The driver's connection to com.apple.MTLCompilerService answers its Metal source and stitched requests with the
//     system's compiler library, called in this process. Other clients (Metal's own reference device) get a named
//     connection too and reach the service.
// DIRECT_SERVICE_LOG=FILE gets a line per request: its kind ("build", "hit" or Metal's request type), its size and digest,
// and the reply's.
#import <Metal/Metal.h>
#include "metal-service.h"
#include <CommonCrypto/CommonDigest.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <xpc/xpc.h>

DirectServiceStandIn& directServiceStandIn()
{
    static auto* value = [] {
        auto* made = new DirectServiceStandIn; // compiles may outlive main
        made->dies = getenv("DIRECT_SERVICE_DIES") != nullptr;
        return made;
    }();
    return *value;
}

using Build = int (*)(void*, const void*, size_t, uint32_t, const void*, size_t, const void**, size_t*, const void**, size_t*,
                      const void**, size_t*, const char**);
@protocol DirectDeviceCallbacks
- (void*)computeFunctionKeyWithComputePipelineDescriptor:(id)descriptor options:(NSUInteger)options keySize:(NSUInteger*)size;
- (void)freeComputeFunctionKey:(void*)key keySize:(NSUInteger)size;
- (id)newComputeVariantWithCompilerOutput:(id)output pipelineStatisticsOutput:(id)statistics;
- (id)newComputePipelineWithDescriptor:(id)descriptor variant:(id)variant errorMessage:(NSString**)message;
- (int)llvmVersion;
- (id)compiler;
@end

static NSString* hex(const void* bytes, size_t size)
{
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, CC_LONG(size), digest);
    NSMutableString* text = [NSMutableString string];
    for (const auto byte : digest)
        [text appendFormat:@"%02x", byte];
    return text;
}
static NSString* cacheFile(const std::string& name)
{
    const char* directory = getenv("DIRECT_SERVICE_CACHE");
    return directory ? [@(directory) stringByAppendingPathComponent:hex(name.data(), name.size())] : nil;
}
static void note(const char* kind, const void* request, size_t bytes, const void* reply, size_t size)
{
    static FILE* log = getenv("DIRECT_SERVICE_LOG") ? fopen(getenv("DIRECT_SERVICE_LOG"), "a") : nullptr;
    if (log && fprintf(log, "%s %zu %s %zu %s\n", kind, bytes, hex(request, bytes).UTF8String, size, hex(reply, size).UTF8String))
        fflush(log);
}

@interface StandInCompiler : NSObject
@end
@implementation StandInCompiler {
    std::array<uint8_t, 32> _identity;
    void* _library;
    __unsafe_unretained id<DirectDeviceCallbacks> _device;
}
- (instancetype)initWithTargetData:(dispatch_data_t)target cacheUUID:(const uint8_t*)uuid pluginPath:(NSString*)path
                            device:(id)device compilerFlags:(NSUInteger)flags
{
    (void)target;
    self = [super init];
    if (!self)
        return nil;
    memcpy(_identity.data(), uuid, 32);
    _device = device;
    _library = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
    directServiceStandIn().plugin = path.UTF8String;
    directServiceStandIn().flags = flags;
    directServiceStandIn().compilers++;
    return self;
}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)descriptor options:(NSUInteger)options
                                 reflection:(void*)reflection error:(NSError**)error completionHandler:(id)handler
{
    (void)reflection, (void)handler;
    auto& m = directServiceStandIn();
    m.pipelines++;
    m.function = descriptor.computeFunction.name;
    m.bitcode = [_device llvmVersion];
    const auto fail = [&](NSString* why) -> id {
        if (error)
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:2 userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    };
    if (!_library)
        return fail(@"no plugin");
    NSUInteger size = 0;
    void* key = [_device computeFunctionKeyWithComputePipelineDescriptor:descriptor options:options keySize:&size];
    std::string name(reinterpret_cast<const char*>(_identity.data()), 32);
    name.append(static_cast<const char*>(key), size);
    NSData* reply = nil;
    {
        std::lock_guard lock(m.mutex);
        if (const auto hit = m.cache.find(name); hit != m.cache.end())
            reply = hit->second;
    }
    NSString* file = cacheFile(name);
    if (!reply && file)
        reply = [NSData dataWithContentsOfFile:file];
    const bool hit = reply != nil;
    if (!reply) {
        if (m.dies) {
            [_device freeComputeFunctionKey:key keySize:size];
            return fail(@"Compiler encountered XPC_ERROR_CONNECTION_INTERRUPTED (is the OS shutting down?)");
        }
        const auto create = (void* (*)(const void*, size_t))dlsym(_library, "MTLCompilerCreate");
        const auto build = (Build)dlsym(_library, "MTLCompilerBuildRequestWithSerializedBitcode");
        const auto release = (void (*)(void*))dlsym(_library, "MTLCompilerReleaseReply");
        const auto destroy = (void (*)(void*))dlsym(_library, "MTLCompilerDelete");
        void* plugin = create(_identity.data(), 32);
        const void* outputs[3]{};
        size_t sizes[3]{};
        const char* why = nullptr;
        m.builds++;
        const int status = build(plugin, key, size, 0, nullptr, 0, &outputs[0], &sizes[0], &outputs[1], &sizes[1], &outputs[2],
                                 &sizes[2], &why);
        NSString* message = status ? @(why ?: "") : nil;
        if (!status) {
            reply = [NSData dataWithBytes:outputs[0] length:sizes[0]];
            std::lock_guard lock(m.mutex);
            m.cache[name] = reply;
            if (file)
                [reply writeToFile:file atomically:YES];
            release(plugin);
        }
        destroy(plugin);
        if (status) {
            [_device freeComputeFunctionKey:key keySize:size];
            return fail(message);
        }
    }
    note(hit ? "hit" : "build", key, size, reply.bytes, reply.length);
    [_device freeComputeFunctionKey:key keySize:size];
    // Two pieces, as a reply that arrives over XPC may be.
    dispatch_data_t first = dispatch_data_create(reply.bytes, reply.length / 2, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    dispatch_data_t second = dispatch_data_create((const char*)reply.bytes + reply.length / 2, reply.length - reply.length / 2, nil,
                                                  DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id variant = [_device newComputeVariantWithCompilerOutput:dispatch_data_create_concat(first, second) pipelineStatisticsOutput:nil];
    NSString* message = nil;
    return [_device newComputePipelineWithDescriptor:descriptor variant:variant errorMessage:&message];
}
@end

// ---- Metal source: one connection is one dictionary, and a request is a call

static const char serviceKey = 0;

static void buildSource(uint32_t type, const void* request, size_t bytes, xpc_object_t answer)
{
    typedef void (^Reply)(int32_t, const void*, size_t, const char*);
    static void* service;
    static void (*build)(void*, void*, uint32_t, const void*, size_t, Reply);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void* library = dlopen("/System/Library/PrivateFrameworks/MTLCompiler.framework/MTLCompiler", RTLD_NOW);
        const auto create = reinterpret_cast<void* (*)(const char*)>(dlsym(library, "MTLCodeGenServiceCreate"));
        build = reinterpret_cast<decltype(build)>(dlsym(library, "MTLCodeGenServiceBuildRequest"));
        service = create("");
    });
    ++directServiceStandIn().sources;
    build(service, nullptr, type, request, bytes, ^(int32_t status, const void* reply, size_t length, const char* message) {
        xpc_dictionary_set_uint64(answer, "error", uint64_t(status));
        if (status)
            xpc_dictionary_set_string(answer, "errorMessage", message ?: "");
        else
            xpc_dictionary_set_data(answer, "reply", reply, length);
        note(std::to_string(type).c_str(), request, bytes, reply ?: message ?: "", reply ? length : 0);
    });
}

static XPC_RETURNS_RETAINED xpc_connection_t connectionCreate(const char* name, dispatch_queue_t queue)
{
    if (!name || strcmp(name, "com.apple.MTLCompilerService"))
        return xpc_connection_create(name, queue);
    // A named connection of the service: Metal's own client sets its instance on it (xpc_connection_set_instance traps on one
    // made without a name), and its own requests go to the service. The driver's send, answered here, never reaches it.
    xpc_connection_t connection = xpc_connection_create(name, queue);
    objc_setAssociatedObject(connection, &serviceKey, @YES, OBJC_ASSOCIATION_RETAIN);
    return connection;
}

// The compiler recurses deeply: a thread of its own with the service's stack, one at a time.
static void sendWithReply(xpc_connection_t connection, xpc_object_t message, dispatch_queue_t queue, xpc_handler_t handler)
{
    if (!objc_getAssociatedObject(connection, &serviceKey))
        return xpc_connection_send_message_with_reply(connection, message, queue, handler);
    dispatch_block_t work = ^{
        static auto* serial = new std::mutex;
        xpc_object_t answer = xpc_dictionary_create(nullptr, nullptr, 0);
        const auto type = xpc_dictionary_get_uint64(message, "requestType");
        size_t bytes = 0;
        if (const void* request = xpc_dictionary_get_data(message, "data", &bytes); request && type != 9) {
            std::lock_guard lock(*serial);
            buildSource(uint32_t(type), request, bytes, answer);
        }
        dispatch_async(queue, ^{ handler(answer); });
    };
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 16u << 20);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    pthread_create(&thread, &attributes, [](void* block) -> void* {
        @autoreleasepool {
            ((__bridge_transfer dispatch_block_t)block)();
        }
        return nullptr;
    }, (__bridge_retained void*)work);
    pthread_attr_destroy(&attributes);
}

#define INTERPOSE(replacement, system) \
    __attribute__((used, section("__DATA,__interpose"))) \
    static const void* const bind_##system[] = {reinterpret_cast<const void*>(&replacement), \
                                                reinterpret_cast<const void*>(&system)}
INTERPOSE(connectionCreate, xpc_connection_create);
INTERPOSE(sendWithReply, xpc_connection_send_message_with_reply);

__attribute__((constructor)) static void install()
{
    const SEL selector = @selector(initWithTargetData:cacheUUID:pluginPath:device:compilerFlags:);
    const Method method = class_getInstanceMethod(objc_getClass("MTLCompiler"), selector);
    typedef id (*Init)(id, SEL, dispatch_data_t, const uint8_t*, NSString*, id, NSUInteger);
    static Init system;
    system = reinterpret_cast<Init>(method_getImplementation(method));
    method_setImplementation(method, imp_implementationWithBlock(^id(__unsafe_unretained id self, dispatch_data_t target,
                                                                    const uint8_t* uuid, NSString* path, id device,
                                                                    NSUInteger flags) {
        if (![path.lastPathComponent isEqualToString:@"libpiano_a830_compiler.dylib"])
            return system(self, selector, target, uuid, path, device, flags);
        return (__bridge id)CFBridgingRetain([[StandInCompiler alloc] initWithTargetData:target cacheUUID:uuid pluginPath:path
                                                                                 device:device compilerFlags:flags]);
    }));
}
