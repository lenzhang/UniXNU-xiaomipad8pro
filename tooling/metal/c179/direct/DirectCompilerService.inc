/* SPDX-License-Identifier: MIT */
// Metal source, stitched and specialized requests (codegen request types 13, 14, 15) are compiled in Apple's own compiler
// process, MTLCompilerService (Metal.framework's XPC service), as Metal does for its own devices, and not in the client.
//
// Why: in the client, MTLCompiler's LLVM (libGPUCompilerImplLazy, loaded from disk) is bound by dyld's weak-definition
// coalescing to whatever LLVM the app already loaded. Blender's OSL (liboslexec.dylib) exports llvm::PassManager<Module>::run
// and AnalysisManager<Module>::getResultImpl as weak definitions, so Apple's compiler ran Blender's LLVM and crashed at the
// first newLibraryWithSource: (pad1 Step 78, RCA-blender-crash-1219.md). Any app that ships an LLVM does the same. In
// MTLCompilerService the compiler shares no image namespace with the app.
//
// The protocol (Metal's own client on macOS 27.2, the same service on the tablet's 27.3, both measured): a connection to
// "com.apple.MTLCompilerService" (one service instance per connection), {requestType 9} first, which answers an empty
// dictionary; then per request {requestType, data, llvmVersion, sandboxTokens} -> {error 0, reply} where reply is the same
// buffer MTLCodeGenServiceBuildRequest hands its reply block in process (u32 header size at 8, u32 warning size at 12, then
// the warnings and the metallib), or {error N, errorMessage}. llvmVersion names the MTLCompiler.framework version directory
// to load; without it the service aborts (validateLLVMVersion). The service runs in its own sandbox: the client hands it a
// read-write sandbox extension for its temporary directory, which holds the module cache (-fmodules-cache-path) and the
// dynamic-library inputs the source compiler's linker reads. Without the module cache each request costs ~150 ms more.
//
// The client never loads MTLCompiler: the reply cache keys on the LC_UUID that dyld's shared cache records for the version's
// MTLCompiler, read without loading it.
//
// Failure handling: a request waits at most directCompileWaitLimit. A service that dies during a request (crash, kill) is
// replaced and the request sent once more; a timeout cancels the connection (the service instance ends with it) and fails
// the request with a message. Nothing compiles in the client: without the service a request fails and says so.
//
// The second half of this file sends the Direct compiler's own requests (AIR and SPIR-V to A830 code) to the same service.
#include <xpc/xpc.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <sys/stat.h>
#include <uuid/uuid.h>

// Declared here: this file is read inside a namespace, where <sys/sysctl.h> would declare a second struct timespec.
extern "C" int sysctlbyname(const char*, void*, size_t*, void*, size_t);
extern "C" char* sandbox_extension_issue_file(const char* extension_class, const char* path, uint32_t flags);
extern "C" const char* const APP_SANDBOX_READ_WRITE;
struct DirectSharedCacheText {
    uint32_t version;
    uint64_t loadAddressUnslid;
    uint64_t textSegmentSize;
    uuid_t dylibUuid;
    const char* path;
    uint64_t textSegmentOffset;
};
extern "C" int dyld_shared_cache_iterate_text(const uuid_t cacheUuid, void (^callback)(const DirectSharedCacheText* info));
extern "C" bool _dyld_get_shared_cache_uuid(uuid_t uuid);

#ifndef DIRECT_COMPILER_SERVICE_NAME
#define DIRECT_COMPILER_SERVICE_NAME "com.apple.MTLCompilerService"
#endif
static const char kDirectCompilerFramework[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework";

struct DirectCompilerIdentity {
    uint64_t version = 0;      // the Versions/N directory the service loads; 0 = none found
    unsigned char uuid[16] = {};
    bool haveUuid = false;
};

static bool directDecimal(const char* text, uint64_t* value)
{
    if (!text || !*text)
        return false;
    uint64_t parsed = 0;
    for (const char* c = text; *c; c++) {
        if (*c < '0' || *c > '9')
            return false;
        const uint64_t digit = uint64_t(*c - '0');
        if (parsed > (UINT64_MAX - digit) / 10)   // the real bound: uint64 overflow (was UINT32_MAX, review79)
            return false;
        parsed = parsed * 10 + digit;
    }
    *value = parsed;
    return parsed != 0;
}

// The LC_UUID of a Mach-O file on disk (thin, or the arm64/arm64e slice of a fat file): for a compiler that is not in the
// shared cache.
static bool directFileUuid(const char* path, unsigned char uuid[16])
{
    NSData* file = [NSData dataWithContentsOfFile:@(path) options:NSDataReadingMappedIfSafe error:nil];
    const uint8_t* bytes = static_cast<const uint8_t*>(file.bytes);
    const size_t length = file.length;
    auto thin = [&](size_t at, size_t size) -> bool {
        if (size < sizeof(mach_header_64) || at > length || size > length - at)
            return false;
        mach_header_64 header;
        memcpy(&header, bytes + at, sizeof header);
        if (header.magic != MH_MAGIC_64 || header.sizeofcmds > size - sizeof header)
            return false;
        size_t offset = sizeof header;
        for (uint32_t i = 0; i < header.ncmds; i++) {
            load_command command;
            if (offset + sizeof command > sizeof header + header.sizeofcmds)
                return false;
            memcpy(&command, bytes + at + offset, sizeof command);
            if (command.cmdsize < sizeof command || command.cmdsize > sizeof header + header.sizeofcmds - offset)
                return false;
            if (command.cmd == LC_UUID && command.cmdsize >= sizeof(uuid_command)) {
                memcpy(uuid, bytes + at + offset + offsetof(uuid_command, uuid), 16);
                return true;
            }
            offset += command.cmdsize;
        }
        return false;
    };
    if (length < sizeof(fat_header))
        return false;
    fat_header fat;
    memcpy(&fat, bytes, sizeof fat);
    if (OSSwapBigToHostInt32(fat.magic) != FAT_MAGIC)
        return thin(0, length);
    const uint32_t count = OSSwapBigToHostInt32(fat.nfat_arch);
    for (uint32_t i = 0; i < count && sizeof fat + (i + 1) * sizeof(fat_arch) <= length; i++) {
        fat_arch arch;
        memcpy(&arch, bytes + sizeof fat + i * sizeof arch, sizeof arch);
        if (OSSwapBigToHostInt32(static_cast<uint32_t>(arch.cputype)) == CPU_TYPE_ARM64 &&
            thin(OSSwapBigToHostInt32(arch.offset), OSSwapBigToHostInt32(arch.size)))
            return true;
    }
    return false;
}

// Which compiler the service is to load and a device reports (llvmVersion), found without loading it: first the
// version the loaded Metal.framework names among its C strings (the compiler Metal itself uses, and its devices report:
// 32023 on macOS 27.2 and 27.3); then the Versions/Current link's target (32024 on those systems, which is not the
// llvmVersion devices report: the real MTLCompilerService refuses it with "Cannot compile for given LLVM version");
// then the highest version directory. Then that version's LC_UUID from the shared cache (or the file).
static DirectCompilerIdentity directCompilerIdentity()
{
    DirectCompilerIdentity identity;
    {
        static const char kPrefix[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
        for (uint32_t i = 0, n = _dyld_image_count(); i < n && !identity.version; i++) {
            const char* name = _dyld_get_image_name(i);
            const char* slash = name ? strrchr(name, '/') : nullptr;
            if (!slash || !strstr(name, "/Metal.framework/") || strcmp(slash, "/Metal"))
                continue;
            unsigned long size = 0;
            const char* strings = (const char*)getsectiondata(
                (const struct mach_header_64*)_dyld_get_image_header(i), "__TEXT", "__cstring", &size);
            for (unsigned long at = 0; strings && at + sizeof kPrefix < size;) {
                const char* text = strings + at;
                const size_t length = strnlen(text, size - at);
                if (!strncmp(text, kPrefix, sizeof kPrefix - 1) && length > sizeof kPrefix &&
                    !strcmp(text + length - 12, "/MTLCompiler")) {
                    std::string number(text + sizeof kPrefix - 1, length - (sizeof kPrefix - 1) - 12);
                    if (directDecimal(number.c_str(), &identity.version))
                        break;
                }
                at += length + 1;
            }
        }
    }
    if (!identity.version) {
        char link[64] = {};
        const std::string current = std::string(kDirectCompilerFramework) + "/Versions/Current";
        const ssize_t linked = readlink(current.c_str(), link, sizeof link - 1);
        if (linked > 0) {
            link[linked] = 0;
            directDecimal(link, &identity.version);
        }
    }
    if (!identity.version) {
        for (NSString* entry in [NSFileManager.defaultManager
                 contentsOfDirectoryAtPath:[@(kDirectCompilerFramework) stringByAppendingString:@"/Versions"] error:nil]) {
            uint64_t version = 0;
            if (directDecimal(entry.UTF8String, &version) && version > identity.version)
                identity.version = version;
        }
    }
    if (!identity.version)
        return identity;
    const std::string path = std::string(kDirectCompilerFramework) + "/Versions/" + std::to_string(identity.version) +
                             "/MTLCompiler";
    uuid_t cache;
    if (_dyld_get_shared_cache_uuid(cache)) {
        __block bool found = false;
        unsigned char* uuid = identity.uuid;
        const char* wanted = path.c_str();
        dyld_shared_cache_iterate_text(cache, ^(const DirectSharedCacheText* info) {
            if (!found && info->path && !strcmp(info->path, wanted)) {
                memcpy(uuid, info->dylibUuid, 16);
                found = true;
            }
        });
        identity.haveUuid = found;
    }
    if (!identity.haveUuid)
        identity.haveUuid = directFileUuid(path.c_str(), identity.uuid);
    return identity;
}

// One answer from the service, shared between the waiting caller and the reply handler (which may run after a timeout).
struct DirectCompilerAnswer {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    xpc_object_t reply = nil;
};

enum class DirectServiceOutcome { answered, interrupted, invalid, timedOut };

struct DirectCompilerService {
    std::timed_mutex lock;                  // one request at a time, as in process
    xpc_connection_t connection = nullptr;  // guarded by lock
    std::atomic<uint64_t> requests{0}, replaced{0};
};
static DirectCompilerService& directCompilerService()
{
    [[clang::no_destroy]] static DirectCompilerService service;
    return service;
}

static void directDropCompilerConnection(DirectCompilerService& service)
{
    if (!service.connection)
        return;
    xpc_connection_cancel(service.connection);
    service.connection = nullptr;
}

static DirectServiceOutcome directServiceSend(xpc_connection_t connection, xpc_object_t message,
                                              std::chrono::steady_clock::time_point until, xpc_object_t* reply)
{
    auto answer = std::make_shared<DirectCompilerAnswer>();
    xpc_connection_send_message_with_reply(connection, message,
        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(xpc_object_t object) {
            answer->reply = object;
            dispatch_semaphore_signal(answer->done);
        });
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(until - std::chrono::steady_clock::now());
    const int64_t wait = left.count() > 0 ? left.count() : 0;
    if (dispatch_semaphore_wait(answer->done, dispatch_time(DISPATCH_TIME_NOW, wait)))
        return DirectServiceOutcome::timedOut;
    *reply = answer->reply;
    if (xpc_get_type(*reply) == XPC_TYPE_DICTIONARY)
        return DirectServiceOutcome::answered;
    return *reply == XPC_ERROR_CONNECTION_INVALID ? DirectServiceOutcome::invalid : DirectServiceOutcome::interrupted;
}

static DirectServiceOutcome directCompilerConnect(DirectCompilerService& service, std::chrono::steady_clock::time_point until)
{
    if (service.connection)
        return DirectServiceOutcome::answered;
    xpc_connection_t connection = xpc_connection_create(DIRECT_COMPILER_SERVICE_NAME, nullptr);
    if (!connection)
        return DirectServiceOutcome::invalid;
    xpc_connection_set_event_handler(connection, ^(xpc_object_t) {});
    xpc_connection_resume(connection);
    xpc_object_t hello = xpc_dictionary_create(nullptr, nullptr, 0);
    xpc_dictionary_set_uint64(hello, "requestType", 9);
    xpc_object_t reply = nullptr;
    const DirectServiceOutcome outcome = directServiceSend(connection, hello, until, &reply);
    if (outcome != DirectServiceOutcome::answered) {
        xpc_connection_cancel(connection);
        return outcome;
    }
    service.connection = connection;
    return outcome;
}

static const DirectCompilerIdentity& directCompiler()
{
    static DirectCompilerIdentity identity;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        identity = directCompilerIdentity();
        os_log(OS_LOG_DEFAULT, "native-metal: compiler service %{public}s llvmVersion=%llu uuid=%{public}s",
               DIRECT_COMPILER_SERVICE_NAME, (unsigned long long)identity.version, identity.haveUuid ? "yes" : "no");
    });
    return identity;
}

static NSData* codeGenRequest(uint32_t type, const std::vector<uint8_t>& request, NSString** warnings, NSString** failure)
{
    DirectCompilerService& service = directCompilerService();
    const DirectCompilerIdentity& identity = directCompiler();
    if (!identity.version) {
        // No compiler version to name: the service would refuse every request.
        *warnings = nil;
        *failure = @"the system's Metal compiler (MTLCompiler.framework) is not available";
        return nil;
    }
    NSString* cached = identity.haveUuid ? shaderCachePath(identity.uuid, type, request) : nil;
    NSData* kept = nil;
    NSString* keptWarnings = nil;
    if (shaderCacheRead(cached, &kept, &keptWarnings)) {
        *warnings = keptWarnings;
        *failure = nil;
        return kept;
    }

    const auto until = std::chrono::steady_clock::now() + directCompileWaitLimit;
    std::unique_lock<std::timed_mutex> guard(service.lock, until);
    if (!guard.owns_lock()) {
        directCompilerWait.timeout();
        *warnings = nil;
        *failure = @"Metal compiler timed out";
        return nil;
    }
    service.requests.fetch_add(1, std::memory_order_relaxed);
    xpc_object_t message = xpc_dictionary_create(nullptr, nullptr, 0);
    xpc_dictionary_set_uint64(message, "requestType", type);
    xpc_dictionary_set_data(message, "data", request.data(), request.size());
    xpc_dictionary_set_uint64(message, "llvmVersion", identity.version);
    xpc_object_t tokens = xpc_array_create(nullptr, 0);
    if (char* token = sandbox_extension_issue_file(APP_SANDBOX_READ_WRITE, NSTemporaryDirectory().fileSystemRepresentation, 0)) {
        xpc_array_set_string(tokens, XPC_ARRAY_APPEND, token);
        free(token);
    }
    xpc_dictionary_set_value(message, "sandboxTokens", tokens);

    xpc_object_t reply = nullptr;
    DirectServiceOutcome outcome = DirectServiceOutcome::invalid;
    for (int attempt = 0; attempt < 2; attempt++) {
        outcome = directCompilerConnect(service, until);
        if (outcome == DirectServiceOutcome::answered)
            outcome = directServiceSend(service.connection, message, until, &reply);
        if (outcome == DirectServiceOutcome::answered || outcome == DirectServiceOutcome::timedOut)
            break;
        // The service died or could not be started: a new instance gets the request once more.
        directDropCompilerConnection(service);
        service.replaced.fetch_add(1, std::memory_order_relaxed);
    }
    if (outcome == DirectServiceOutcome::timedOut) {
        directDropCompilerConnection(service);
        directCompilerWait.timeout();
        *warnings = nil;
        *failure = @"Metal compiler timed out";
        return nil;
    }
    if (outcome != DirectServiceOutcome::answered) {
        *warnings = nil;
        *failure = outcome == DirectServiceOutcome::invalid ? @"the Metal compiler service cannot be reached"
                                                            : @"the Metal compiler service stopped while compiling";
        return nil;
    }
    const uint64_t status = xpc_dictionary_get_uint64(reply, "error");
    size_t length = 0;
    const uint8_t* bytes = static_cast<const uint8_t*>(xpc_dictionary_get_data(reply, "reply", &length));
    uint32_t header = 0, warning = 0;
    if (bytes && length >= 16) {
        memcpy(&header, bytes + 8, 4);
        memcpy(&warning, bytes + 12, 4);
    }
    if (status || !bytes || length < 16 || (uint64_t)header + warning > length) {
        const char* why = xpc_dictionary_get_string(reply, "errorMessage");
        *warnings = nil;
        *failure = why && *why ? @(why) : [NSString stringWithFormat:@"the Metal compiler failed (status %llu)",
                                                                      (unsigned long long)status];
        return nil;
    }
    NSString* warned = warning ? [[NSString alloc] initWithBytes:bytes + header length:warning encoding:NSUTF8StringEncoding]
                               : nil;
    NSData* metallib = [NSData dataWithBytes:bytes + header + warning length:length - header - warning];
    *warnings = warned;
    *failure = nil;
    shaderCacheWrite(cached, metallib, warned);
    return metallib;
}

// ---- the Direct compiler
//
// AIR and SPIR-V become A830 code in the same service, in libpiano_a830_compiler.dylib beside the driver library. Metal does
// everything between the two: its MTLCompiler starts the service, hands the plugin's path over, keeps every reply in its
// cache in memory and on disk, and replaces a service that died.
//
// Metal caches a driver's compute function under the compiler's identity, the function and the driver's key for it, and
// gives all of them to the plugin. The function here is always the same empty one (service/DirectTargetCarrier.metal) and
// the key is the whole request, so equal requests of equal builds are one entry and nothing else can be. Metal asks for
// the key on the thread that makes the pipeline, so the request waits in that thread's directTargetRequest. The reply comes
// back as the pipeline's code, and the pipeline has no other use.
struct DirectTargetRequest {
    const void* bytes = nullptr;
    size_t size = 0;
};
static thread_local DirectTargetRequest directTargetRequest;
static id directTargetDriver;       // the Direct device, for what Metal asks and its device class does not answer
static char directTargetReply;      // the association a variant and its pipeline have their reply under

// What the service hands the plugin: serialized bitcode (bit 8), with stage-in fetches written out (bits 3 and 4), of which
// the empty function has none. The values are those of onepluspad-2pro-macos 8ba1bacd, userland/metal/shader_abi.h, and the
// feature profile, under which Metal's device class has a Mac GPU's limits, is that of its driver/Capabilities.mm.
static constexpr NSUInteger directTargetFlags = 1u << 3 | 1u << 4 | 1u << 8;
static constexpr NSUInteger directTargetProfile = 10001;

// objc_msgSend as the initializer SELECTOR of a new object of CLS. The classes are Metal's and have no public headers.
template<class... Arguments>
static id directTargetMake(const char* cls, const char* selector, Arguments... arguments)
{
    typedef id (*Init)(id __attribute__((ns_consumed)), SEL, Arguments...) __attribute__((ns_returns_retained));
    return reinterpret_cast<Init>(objc_msgSend)([objc_getClass(cls) alloc], sel_registerName(selector), arguments...);
}

// The path the service is given for the compiler beside DRIVER. MTLCompilerPluginInterface::init loads a plugin only from
// a path that starts with /System/Library/Extensions/, /System/Library/PrivateFrameworks/ or /Library/GPUBundles/, and
// aborts the service on any other ("Compiler plugin %s is not registered with the MTLCompilerObject"). An installed driver
// is in the App cryptex, and dyld names it by that path; its bundle in /System/Library/Extensions has a link to each file.
// EXTENSIONS is that folder, a parameter for the test.
static NSString* directTargetPluginPath(NSString* driver, NSString* extensions = @"/System/Library/Extensions")
{
    NSString* const name = @"libpiano_a830_compiler.dylib";
    NSString* folder = [driver stringByDeletingLastPathComponent];
    NSString* beside = [folder stringByAppendingPathComponent:name];
    NSString* bundle = [[folder stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
    NSString* listed = [NSString stringWithFormat:@"%@/%@/Contents/MacOS/%@", extensions, bundle.lastPathComponent, name];
    struct stat a, b;
    const bool same = !stat(beside.fileSystemRepresentation, &a) && !stat(listed.fileSystemRepresentation, &b) &&
                      a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    return same ? listed : beside;
}

static id directMakeTargetCompiler(id device)
{
    Dl_info driver{};
    if (!dladdr(reinterpret_cast<const void*>(piano_target_connect), &driver) || !driver.dli_fname)
        return nil;
    NSString* plugin = directTargetPluginPath(@(driver.dli_fname));
    uint8_t identity[32];
    piano_target_identity(identity);
    dispatch_data_t target = dispatch_data_create(identity, sizeof identity, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return directTargetMake("MTLCompiler", "initWithTargetData:cacheUUID:pluginPath:device:compilerFlags:", target,
                            static_cast<const uint8_t*>(identity), plugin, device, directTargetFlags);
}

// A device of Metal's class that only compiles. The driver's own device is not it: what that one answers is what apps see,
// and it has its own libraries and pipelines where these are Metal's.
static Class directTargetDeviceClass()
{
    Class base = objc_getClass("_MTLDevice");
    Class cls = base ? objc_allocateClassPair(base, "NAMDirectCompilerDevice", 0) : Nil;
    if (!cls)
        return Nil;
    const auto add = [cls](const char* name, const char* types, auto method) {
        class_addMethod(cls, sel_registerName(name), reinterpret_cast<IMP>(method), types);
    };
    add("compiler", "@@:", +[](id self, SEL) -> id {
        static id compiler;
        static dispatch_once_t once;
        dispatch_once(&once, ^{ compiler = directMakeTargetCompiler(self); });
        return compiler;
    });
    add("llvmVersion", "i@:", +[](id, SEL) -> int { return int(directCompiler().version); });
    // Metal's class answers for Apple's GPUs: one process of the service, with a thread for each core. Only requests for
    // those GPUs share a process; those of any other driver wait until it has nothing else to do, so all pipelines of a
    // program compiled on one core. One thread for each process, then, and Metal starts the next process when those
    // before it are busy. Until a program asks for the most, the cores of the faster kind are left to it.
    // onepluspad-2pro-macos e5a391e7, userland/metal/driver/Compiler.mm.
    add("threadsPerCompilerProcess", "i@:", +[](id, SEL) -> int { return 1; });
    add("maximumCompilerProcessesCount", "i@:", +[](id, SEL) -> int {
        return int(NSProcessInfo.processInfo.activeProcessorCount);
    });
    add("defaultCompilerProcessesCount", "i@:", +[](id, SEL) -> int {
        int cores = 0;
        size_t size = sizeof cores;
        const bool kinds = !sysctlbyname("hw.perflevel1.logicalcpu", &cores, &size, nullptr, 0) && cores > 0;
        const int all = int(NSProcessInfo.processInfo.activeProcessorCount);
        return kinds ? std::min(cores, all) : all;
    });
    add("featureProfile", "Q@:", +[](id, SEL) -> NSUInteger { return directTargetProfile; });
    add("targetDeviceArchitecture", "@@:", +[](id, SEL selector) -> id {
        return reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(directTargetDriver, selector);
    });
    add("forwardingTargetForSelector:", "@@::", +[](id, SEL, SEL) -> id { return directTargetDriver; });
    add("computeFunctionKeyWithComputePipelineDescriptor:options:keySize:", "^v@:@Q^Q",
        +[](id, SEL, MTLComputePipelineDescriptor*, NSUInteger, NSUInteger* size) -> void* {
            void* key = malloc(std::max<size_t>(directTargetRequest.size, 1));
            *size = key ? directTargetRequest.size : 0;
            if (*size)
                memcpy(key, directTargetRequest.bytes, *size);
            return key;
        });
    add("freeComputeFunctionKey:keySize:", "v@:^vQ", +[](id, SEL, void* key, NSUInteger) { free(key); });
    typedef id (*Variant)(id, SEL, id, id) __attribute__((ns_returns_retained));
    const Variant variant = [](id, SEL, id output, id) __attribute__((ns_returns_retained)) -> id {
        id made = directTargetMake("MTLFunctionVariant", "initWithCompilerOutput:", output);
        objc_setAssociatedObject(made, &directTargetReply, output, OBJC_ASSOCIATION_RETAIN);
        return made;
    };
    add("newComputeVariantWithCompilerOutput:pipelineStatisticsOutput:", "@@:@@", variant);
    typedef id (*Pipeline)(id, SEL, id, id, NSString**) __attribute__((ns_returns_retained));
    const Pipeline pipeline = [](id self, SEL, id descriptor, id code, NSString**) __attribute__((ns_returns_retained)) -> id {
        id made = directTargetMake("_MTLComputePipelineState", "initWithDevice:pipelineStateDescriptor:", self, descriptor);
        objc_setAssociatedObject(made, &directTargetReply, objc_getAssociatedObject(code, &directTargetReply),
                                 OBJC_ASSOCIATION_RETAIN);
        return made;
    };
    add("newComputePipelineWithDescriptor:variant:errorMessage:", "@@:@@^@", pipeline);
    objc_registerClassPair(cls);
    return cls;
}

struct DirectTarget {
    id<MTLDevice> device;
    id<MTLFunction> carrier;
    NSError* failure;
};
static const DirectTarget& directTarget()
{
    [[clang::no_destroy]] static const DirectTarget target = [] {
        DirectTarget made{[[directTargetDeviceClass() alloc] init], nil, nil};
        size_t size = 0;
        const void* bytes = piano_target_carrier(&size);
        dispatch_data_t data = dispatch_data_create(bytes, size, nil, ^{}); // the driver library's own constant
        NSError* __autoreleasing failure = nil;
        made.carrier = [[made.device newLibraryWithData:data error:&failure] newFunctionWithName:@"piano_direct_compiler"];
        made.failure = failure;
        return made;
    }();
    return target;
}

static bool directTargetSend(void*, const void* request, size_t bytes, piano_target_receiver receive, void* receiver,
                             char* error, size_t capacity)
{
    @autoreleasepool {
        const DirectTarget& target = directTarget();
        NSError* __autoreleasing failure = target.failure;
        id<MTLComputePipelineState> made = nil;
        if (target.carrier) {
            MTLComputePipelineDescriptor* descriptor = [MTLComputePipelineDescriptor new];
            descriptor.computeFunction = target.carrier;
            directTargetRequest = {request, bytes};
            made = [target.device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                  error:&failure];
            directTargetRequest = {};
        }
        dispatch_data_t reply = made ? objc_getAssociatedObject(made, &directTargetReply) : nil;
        if (!reply) {
            snprintf(error, capacity, "%s", failure ? failure.localizedDescription.UTF8String
                                                    : "the Metal compiler service did not answer the Direct driver");
            return false;
        }
        const void* first = nullptr;
        size_t size = 0;
        __attribute__((objc_precise_lifetime)) dispatch_data_t mapped = dispatch_data_create_map(reply, &first, &size);
        receive(receiver, first, size);
        return true;
    }
}

// How many pipelines compile at once, and whether a program wants the most: Metal keeps both with its compiler.
static NSUInteger directTargetProcesses() { return directTarget().device.maximumConcurrentCompilationTaskCount; }
static bool directTargetMaximized() { return directTarget().device.shouldMaximizeConcurrentCompilation; }
static void directMaximizeTarget(bool most) { directTarget().device.shouldMaximizeConcurrentCompilation = most; }

// From here on the driver's compiles go through Metal. DRIVER is the process's one Direct device and is never freed.
static void directConnectTarget(id driver)
{
    directTargetDriver = driver;
    piano_target_connect(directTargetSend, nullptr);
}
