/* SPDX-License-Identifier: MIT */

extern "C" bool piano_nam_air_constant_indices(const PianoNamAirLibrary*, const char*, void*,
                                               void (*)(void*, const void*, size_t, uint32_t));

@protocol NAMDirectStitchFunction
- (id)bitcodeData;
@end

@interface NSObject (NAMDirectStitchGraph)
- (NSString*)newDagStringWithGraphs:(NSArray<MTLFunctionStitchingGraph*>*)graphs;
@end

static void appendCompilerWord(std::vector<uint8_t>& request, uint32_t value)
{
    const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
    request.insert(request.end(), bytes, bytes + sizeof(value));
}

static NSData* directFunctionBitcode(NAMDirectFunction* function)
{
    NSString* entry = function.entryName ?: function.name;
    NSData* library = function.libraryBytes;
    NSData* air = metallibFunctionBitcode(static_cast<const uint8_t*>(library.bytes), library.length, entry.UTF8String);
    if (!air.length || (!function.constants.count && !function.entryName))
        return air;

    auto* indices = [NSMutableDictionary<NSString*, NSNumber*> dictionary];
    auto parsed = function.parsedAIR;
    if (!parsed || !piano_nam_air_constant_indices(parsed.get(), entry.UTF8String, (__bridge void*)indices,
        [](void* context, const void* bytes, size_t length, uint32_t index) {
            auto* table = (__bridge NSMutableDictionary*)context;
            auto* name = [[NSString alloc] initWithBytes:bytes length:length encoding:NSUTF8StringEncoding];
            if (name)
                table[name] = @(index);
        }))
        return nil;

    std::vector<uint8_t> constants(sizeof(uint32_t));
    uint32_t count = 0;
    for (NSArray* item in function.constants) {
        id key = item[0];
        NSNumber* index = [key isKindOfClass:NSString.class] ? indices[key] : key;
        if (!index) // Metal ignores named constants the selected function does not declare.
            continue;
        const auto slot = index.unsignedIntegerValue;
        const auto type = [item[1] unsignedIntegerValue];
        NSData* data = item[2];
        if (slot > UINT16_MAX || type > UINT8_MAX || data.length != constantSize(type))
            return nil;
        const uint8_t tag[] = {uint8_t(slot), uint8_t(slot >> 8), uint8_t(type)};
        constants.insert(constants.end(), std::begin(tag), std::end(tag));
        const auto* bytes = static_cast<const uint8_t*>(data.bytes);
        constants.insert(constants.end(), bytes, bytes + data.length);
        ++count;
    }
    std::memcpy(constants.data(), &count, sizeof(count));

    // Compiler request 15 has a fixed header of offset/length pairs plus
    // eight-byte-aligned constants, entry name, AIR and optional export name.
    constexpr size_t header = 0x128;
    const auto align8 = [](size_t size) { return (size + 7) & ~size_t(7); };
    const char* name = entry.UTF8String;
    const char* alias = function.entryName ? function.name.UTF8String : nullptr;
    const size_t nameSize = strlen(name) + 1;
    const size_t aliasSize = alias ? strlen(alias) + 1 : 0;
    if (constants.size() > UINT32_MAX || air.length > UINT32_MAX || nameSize > UINT32_MAX || aliasSize > UINT32_MAX)
        return nil;
    const size_t nameAt = align8(header + constants.size());
    const size_t airAt = align8(nameAt + nameSize);
    const size_t aliasAt = align8(airAt + air.length);
    if (aliasAt + align8(aliasSize) > UINT32_MAX)
        return nil;
    std::vector<uint8_t> request(aliasAt + align8(aliasSize));
    auto field = [&](size_t fieldAt, size_t dataAt, size_t length, const void* data) {
        const uint32_t range[] = {uint32_t(dataAt), uint32_t(length)};
        std::memcpy(request.data() + fieldAt, range, sizeof(range));
        std::memcpy(request.data() + dataAt, data, length);
    };
    field(0x08, header, constants.size(), constants.data());
    field(0x58, nameAt, nameSize, name);
    field(0x60, airAt, air.length, air.bytes);
    if (alias) {
        field(0xa8, aliasAt, aliasSize, alias);
        const uint32_t paddedSize = uint32_t(align8(aliasSize));
        std::memcpy(request.data() + 0xac, &paddedSize, sizeof(paddedSize));
    }
    NSString* warnings = nil;
    NSString* failure = nil;
    NSData* specialized = codeGenRequest(15, request, &warnings, &failure);
    NSData* result = metallibFunctionBitcode(static_cast<const uint8_t*>(specialized.bytes), specialized.length, alias ?: name);
    if (!result)
        fprintf(stderr, "native-metal direct: cannot specialize stitched function %s: %s\n", alias ?: name,
                failure.UTF8String ?: "no AIR returned");
    return result;
}

static NSData* compileDirectDAG(NSString* dag, NSArray<id<MTLFunction>>* functions, NSString** failure)
{
    const char* text = dag.UTF8String;
    const auto textLength = [dag lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    if (!text || !textLength || strlen(text) != textLength || functions.count > UINT32_MAX) {
        *failure = @"Invalid Metal stitch request";
        return nil;
    }
    std::vector<uint8_t> request;
    appendCompilerWord(request, 0x64616720); // 'dag '
    request.insert(request.end(), text, text + textLength + 1);
    appendCompilerWord(request, 0x6e756d66); // 'numf'
    appendCompilerWord(request, uint32_t(functions.count));
    for (id<MTLFunction> function in functions) {
        id<NAMDirectStitchFunction> source = (id)function;
        const void* bytes = nullptr;
        size_t length = 0;
        __attribute__((objc_precise_lifetime)) id bitcode =
            [function respondsToSelector:@selector(bitcodeData)] ? [source bitcodeData] : nil;
        __attribute__((objc_precise_lifetime)) dispatch_data_t mapped = nil;
        if ([bitcode isKindOfClass:NSData.class]) {
            bytes = [(NSData*)bitcode bytes];
            length = [(NSData*)bitcode length];
        } else if ([bitcode isKindOfClass:object_getClass(dispatch_data_empty)]) {
            mapped = dispatch_data_create_map((dispatch_data_t)bitcode, &bytes, &length);
        }
        if (!bytes || !length || length > UINT32_MAX || request.size() > UINT32_MAX - length) {
            *failure = [NSString stringWithFormat:@"Missing usable bitcode for stitched function %@", function.name];
            return nil;
        }
        appendCompilerWord(request, 0x62697463); // 'bitc'
        appendCompilerWord(request, uint32_t(length));
        const auto* air = static_cast<const uint8_t*>(bytes);
        request.insert(request.end(), air, air + length);
    }
    for (uint32_t tag : {0x6e756d73u, 0x7074666du, 0x61726964u}) { // 'nums', 'ptfm', 'arid'
        appendCompilerWord(request, tag);
        appendCompilerWord(request, 0);
    }
    NSString* warnings = nil;
    return codeGenRequest(14, request, &warnings, failure);
}

static NSData* directDAGKey(NSString* dag, NSArray<id<MTLFunction>>* functions)
{
    auto* key = [NSMutableData data];
    auto appendNumber = [&](uint64_t value) { [key appendBytes:&value length:sizeof(value)]; };
    auto appendData = [&](NSData* data) {
        appendNumber(data ? data.length : UINT64_MAX);
        if (data.length)
            [key appendData:data];
    };
    auto appendString = [&](NSString* string) { appendData([string dataUsingEncoding:NSUTF8StringEncoding]); };
    appendString(dag);
    appendNumber(functions.count);
    for (id function in functions) {
        // Foreign objects can provide bitcode dynamically. Only cache functions
        // whose specialization inputs and originating library we own.
        if (![function isMemberOfClass:NAMDirectFunction.class])
            return nil;
        auto* direct = (NAMDirectFunction*)function;
        auto parsed = direct.parsedAIR;
        if (!parsed)
            return nil;
        [key appendBytes:piano_nam_air_library_hash(parsed.get()) length:CC_SHA256_DIGEST_LENGTH];
        appendString(direct.name);
        appendString(direct.entryName);
        appendNumber(direct.constants.count);
        for (NSArray* constant in direct.constants) {
            id selector = constant[0];
            const bool named = [selector isKindOfClass:NSString.class];
            appendNumber(named);
            if (named)
                appendString(selector);
            else
                appendNumber([selector unsignedLongLongValue]);
            appendNumber([constant[1] unsignedLongLongValue]);
            appendData(constant[2]);
        }
    }
    if (key.length > UINT32_MAX)
        return nil;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(key.bytes, CC_LONG(key.length), digest);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}

@interface NAMDirectDAGBuild : NSObject
@property(nonatomic,strong) dispatch_group_t done;
@property(nonatomic,strong) NAMDirectLibrary* library;
@property(nonatomic,strong) NSError* error;
@end
@implementation NAMDirectDAGBuild
@end

@interface NAMDirectDAGCache : NSObject
- (NAMDirectLibrary*)libraryForKey:(NSData*)key
    build:(NAMDirectLibrary* (^)(NSError**))compile error:(NSError**)error;
@end

@implementation NAMDirectDAGCache {
    NSCache<NSData*, NAMDirectLibrary*>* _libraries;
    NSMutableDictionary<NSData*, NAMDirectDAGBuild*>* _pending;
}
- (instancetype)init
{
    if ((self = [super init])) {
        _libraries = [NSCache new];
        _libraries.countLimit = 128;
        _libraries.totalCostLimit = 64 * 1024 * 1024;
        _pending = [NSMutableDictionary new];
    }
    return self;
}
- (NAMDirectLibrary*)libraryForKey:(NSData*)key
    build:(NAMDirectLibrary* (^)(NSError**))compile error:(NSError**)error
{
    NAMDirectDAGBuild* request;
    bool leader = false;
    @synchronized(_pending) {
        if (auto* library = [_libraries objectForKey:key]) {
            if (error) *error = nil;
            return library;
        }
        request = _pending[key];
        if (!request) {
            request = [NAMDirectDAGBuild new];
            request.done = dispatch_group_create();
            dispatch_group_enter(request.done);
            _pending[key] = request;
            leader = true;
        }
    }
    if (leader) {
        @try {
            NSError* failure = nil;
            request.library = compile(&failure);
            request.error = failure;
        } @finally {
            @synchronized(_pending) {
                if (request.library)
                    [_libraries setObject:request.library forKey:key cost:request.library.bytes.length];
                [_pending removeObjectForKey:key];
                dispatch_group_leave(request.done);
            }
        }
    } else {
        dispatch_group_wait(request.done, DISPATCH_TIME_FOREVER);
    }
    if (error) *error = request.error;
    return request.library;
}
@end

static id<MTLLibrary> newDirectDAGLibrary(id<MTLDevice> device, NAMDirectDAGCache* cache, NSString* dag,
                                         NSArray<id<MTLFunction>>* functions, NSError** error)
{
    NSData* key = cache ? directDAGKey(dag, functions) : nil;
    auto compile = ^NAMDirectLibrary*(NSError** compileError) {
        NSString* failure = nil;
        NSData* bytes = compileDirectDAG(dag, functions, &failure);
        if (!bytes.length) {
            char classified[240];
            piano::direct::classify_variant_failure(
                failure ? failure.UTF8String : "Metal stitch compiler returned no library",
                classified, sizeof(classified));
            char detail[300];
            std::snprintf(detail, sizeof(detail), "op=newLibraryWithDAG %s", classified);
            piano::direct::record_failure(piano::direct::FailureReason::dispatch_variant_failed, detail);
            if (compileError)
                *compileError = directError(failure ?: @"Metal stitch compiler returned no library", MTLLibraryErrorDomain);
            return nil;
        }
        return (NAMDirectLibrary*)metalLibrary(device, bytes, @"dag", nil, compileError, !key);
    };
    if (!key)
        return compile(error);
    NAMDirectLibrary* cached = [cache libraryForKey:key build:compile error:error];
    if (!cached)
        return nil;
    // MTLLibrary.label belongs to the caller's wrapper. All wrappers can
    // share the immutable parsed library and its original bytes.
    auto* library = [NAMDirectLibrary new];
    library.device = device;
    library.bytes = cached.bytes;
    library.parsedAIR = cached.parsedAIR;
    library.entries = cached.entries;
    library.installName = cached.installName;
    library.origin = cached.origin;
    if (library.bytes.length >= 88 && !memcmp(library.bytes.bytes, "MTLB", 4))
        registerDirectLibrary(library);
    return library;
}
