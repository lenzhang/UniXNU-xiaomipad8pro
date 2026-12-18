/* SPDX-License-Identifier: MIT */
// Store the original AIR container. It carries the install name, exports and
// dependencies, and can be specialized again for each pipeline that imports it.
@implementation NAMDirectDynamicLibrary
- (BOOL)serializeToURL:(NSURL*)url error:(NSError**)error
{
    if (!url.isFileURL) {
        if (error) *error = directError(@"A Metal library requires a file URL", MTLLibraryErrorDomain);
        return NO;
    }
    return [_bytes writeToURL:url options:NSDataWritingAtomic error:error];
}
@end

static NAMDirectDynamicLibrary* directDynamicLibrary(id<MTLDevice> device, NSData* bytes,
                                                      DirectAirLibrary parsed, NSError** error)
{
    auto* result = [NAMDirectDynamicLibrary new];
    if (!parsed || !piano_nam_air_dynamic_library(parsed.get(), true, (__bridge void*)result,
            [](void* context, const void* name, size_t length) {
                auto* library = (__bridge NAMDirectDynamicLibrary*)context;
                library.installName = [[NSString alloc] initWithBytes:name length:length encoding:NSUTF8StringEncoding];
            })) {
        if (error) *error = directError(@"Expected a dynamic Metal library with an install name and linkable AIR",
                                        MTLLibraryErrorDomain);
        return nil;
    }
    result.device = device;
    result.bytes = directAirBytes(parsed, bytes.length);
    result.parsedAIR = std::move(parsed);
    if (error) *error = nil;
    return result;
}

static void directAppendLibraries(std::vector<native::LinkedAirFunction>& links, NSArray* libraries)
{
    for (NAMDirectDynamicLibrary* library in libraries) {
        auto* bytes = library.bytes;
        links.push_back({{static_cast<const std::byte*>(bytes.bytes), bytes.length},
                         library.installName.UTF8String, {}, {}, native::LinkedAirVisibility::dynamic_library});
    }
}

static NSData* directCompileLibrary(id<MTLDevice> device, NSString* source, MTLCompileOptions* options, NSError** error)
{
    NSString* arguments = compileArguments(options);
    if (options.libraryType == MTLLibraryTypeDynamic) {
        if (!options.installName.length) {
            if (error) *error = directError(@"A dynamic Metal library needs an install name", MTLLibraryErrorDomain);
            return nil;
        }
        arguments = [arguments stringByAppendingFormat:@" -dynamiclib -install_name %@", compileArgument(options.installName)];
        const SEL visibilitySel = sel_registerName("compileSymbolVisibility");
        if ([options respondsToSelector:visibilitySel] &&
            ((NSInteger (*)(id, SEL))objc_msgSend)(options, visibilitySel) == 1)
            arguments = [arguments stringByAppendingString:@" -fvisibility hidden"];
    }
    if (options.allowReferencingUndefinedSymbols)
        arguments = [arguments stringByAppendingString:@" -Wl,-undefined,suppress"];
    const SEL maxThreadsSel = sel_registerName("maxTotalThreadsPerThreadgroup");
    if ([options respondsToSelector:maxThreadsSel]) {
        const NSUInteger maxThreads = ((NSUInteger (*)(id, SEL))objc_msgSend)(options, maxThreadsSel);
        if (maxThreads > 0)
            arguments = [arguments stringByAppendingFormat:@" -fmax-total-threads-per-threadgroup=%lu",
                         (unsigned long)maxThreads];
    }
    const SEL requiredThreadsSel = sel_registerName("requiredThreadsPerThreadgroup");
    if ([options respondsToSelector:requiredThreadsSel]) {
        const MTLSize required = ((MTLSize (*)(id, SEL))objc_msgSend)(options, requiredThreadsSel);
        if (required.width && required.height && required.depth)
            arguments = [arguments stringByAppendingFormat:@" -frequired-threads-per-threadgroup=%lu,%lu,%lu",
                         (unsigned long)required.width, (unsigned long)required.height, (unsigned long)required.depth];
    }
    const SEL fbReadSel = sel_registerName("framebufferReadEnabled");
    if ([options respondsToSelector:fbReadSel] &&
        ((BOOL (*)(id, SEL))objc_msgSend)(options, fbReadSel))
        arguments = [arguments stringByAppendingString:@" -fframebuffer-fetch"];
    const SEL loggingSel = sel_registerName("enableLogging");
    if ([options respondsToSelector:loggingSel] &&
        ((BOOL (*)(id, SEL))objc_msgSend)(options, loggingSel))
        arguments = [arguments stringByAppendingString:@" -fmetal-enable-logging"];
    const SEL additionalSel = sel_registerName("additionalCompilerArguments");
    if ([options respondsToSelector:additionalSel]) {
        NSString* additional = ((NSString* (*)(id, SEL))objc_msgSend)(options, additionalSel);
        if ([additional isKindOfClass:NSString.class] && additional.length)
            arguments = [arguments stringByAppendingFormat:@" %@", additional];
    }

    // The source compiler's linker takes file paths. Give it private, unique
    // temporary names. The resulting dependency uses each embedded install name.
    NSFileManager* manager = NSFileManager.defaultManager;
    NSMutableArray* inputs = [NSMutableArray array];
    @try {
        for (NAMDirectDynamicLibrary* library in options.libraries) {
            if (![library isKindOfClass:NAMDirectDynamicLibrary.class] || library.device != device) {
                if (error) *error = directError(@"Foreign Metal library dependency", MTLLibraryErrorDomain);
                return nil;
            }
            auto url = [manager.temporaryDirectory URLByAppendingPathComponent:
                [NSUUID.UUID.UUIDString stringByAppendingPathExtension:@"metallib"]];
            if (![library.bytes writeToURL:url options:NSDataWritingWithoutOverwriting error:error])
                return nil;
            [inputs addObject:url];
            arguments = [arguments stringByAppendingFormat:@" %@", compileArgument([@"-Wl," stringByAppendingString:url.path])];
        }
        NSString* warnings = nil;
        NSString* failure = nil;
        NSData* result = compileMetalSource(source, arguments, &warnings, &failure);
        if (!result && error)
            *error = directError(failure ?: @"Metal source compilation failed", MTLLibraryErrorDomain);
        return result;
    } @finally {
        for (NSURL* url in inputs)
            [manager removeItemAtURL:url error:nil];
    }
}
