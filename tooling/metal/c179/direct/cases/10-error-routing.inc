/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +stub

namespace dm10Fixture {

class Diagnostics {
    std::unique_ptr<FILE, decltype(&fclose)> file{tmpfile(), fclose};
    int saved = -1;

public:
    Diagnostics()
    {
        require(file && fflush(stderr) == 0, "open Direct diagnostics capture");
        saved = dup(STDERR_FILENO);
        require(saved >= 0, "save stderr");
        if (dup2(fileno(file.get()), STDERR_FILENO) < 0) {
            close(saved);
            require(false, "capture stderr");
        }
    }

    ~Diagnostics()
    {
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);
        if (fseek(file.get(), 0, SEEK_SET) == 0) {
            char line[1024];
            while (fgets(line, sizeof(line), file.get()))
                fputs(line, stderr);
        }
    }

    std::string missingSelectors()
    {
        require(fflush(stderr) == 0 && fseek(file.get(), 0, SEEK_SET) == 0, "read Direct diagnostics");
        std::string result;
        char line[1024];
        while (fgets(line, sizeof(line), file.get())) {
            if (std::string_view(line).starts_with("native-metal direct: missing process="))
                result += line;
        }
        require(!ferror(file.get()), "read complete Direct diagnostics");
        return result;
    }
};

void expectOnce(std::string_view log, std::string_view selector)
{
    const auto pattern = " selector=" + std::string(selector) + "\n";
    const auto first = log.find(pattern);
    require(first != std::string_view::npos && log.find(pattern, first + pattern.size()) == std::string_view::npos,
            ("expected one missing-selector diagnostic for " + std::string(selector)).c_str());
}

using FailureCount = uint64_t (*)() noexcept;

void checkFailure(id<MTLCommandQueue> queue, id<MTLBuffer> buffer, id<MTLDrawable> drawable,
                  FailureCount failures, SEL selector, bool onEncoder, void (^send)(id))
{
    const auto before = readStats();
    auto gate = [queue commandBuffer];
    [gate enqueue];
    auto command = [queue commandBuffer];
    auto encoder = [command blitCommandEncoder];
    require(gate && command && encoder, "create queue reservation and failure fixtures");
    const auto beforeMarkers = failures();
    command.label = @"dm10 command buffer";
    encoder.label = @"dm10 encoder";
    [command pushDebugGroup:@"command group"];
    [encoder pushDebugGroup:@"encoder group"];
    [encoder insertDebugSignpost:@"before unsupported call"];
    [encoder popDebugGroup];
    [command popDebugGroup];
    require(failures() == beforeMarkers && !command.error && [encoder.label isEqualToString:@"dm10 encoder"] &&
            [command.label isEqualToString:@"dm10 command buffer"], "debug markers or labels charged a refusal");
    [encoder fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:0x23];
    [command presentDrawable:drawable];
    id<NAMHostMissingCommandEffect> target = onEncoder ? (id)encoder : (id)command;
    class_addProtocol(object_getClass(target), @protocol(NAMHostMissingCommandEffect));
    require([(id)target conformsToProtocol:@protocol(NAMHostMissingCommandEffect)],
            "declare the host's missing command protocol");
    require([target pianoMissingCommandValue] == 0 && [target pianoMissingCommandValue] == 0 && !command.error,
            "optional informational query failed the command buffer");
    if (!onEncoder)
        [encoder endEncoding];
    const auto count = failures();
    send(target);
    NSError* first = command.error;
    require(first && [first.domain isEqualToString:MTLCommandBufferErrorDomain] &&
            [first.localizedDescription containsString:NSStringFromSelector(selector)] &&
            [first.localizedDescription containsString:onEncoder ? encoder.label : command.label],
            "first command error needs its domain, selector and label");
    send(target);
    if (onEncoder)
        [encoder endEncoding];
    [encoder endEncoding];

    __block bool completionSawError = false;
    __block unsigned completions = 0;
    [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        completionSawError = completed.status == MTLCommandBufferStatusError && completed.error == first;
        ++completions;
    }];
    [command commit];
    require(command.status == MTLCommandBufferStatusCommitted && command.error == first,
            "failed command did not stay behind the queue reservation");
    finish(gate);
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusError && command.error == first &&
            completions == 1 && completionSawError,
            "failed command did not complete once with its first error");
    require(failures() == count + 1, "repeated refusals charged the same command buffer more than once");
    const auto after = readStats();
    require(after.compute == before.compute && after.renders == before.renders && after.blits == before.blits &&
            after.retired == before.retired && after.swaps == before.swaps &&
            static_cast<const uint8_t*>(buffer.contents)[0] == 0x5a,
            "failed recording submitted, presented or wrote its destination");
}

void checkUnusedShape(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipeline, id<MTLBuffer> buffer)
{
    struct Launch {
        piano::a830::Size local, groups;
        unsigned shared;
        size_t outputBytes;
        decltype(detail::MockDispatch::air_data) airData;
        bool operator==(const Launch&) const = default;
    };
    static std::vector<Launch> launches;
    launches.clear();
    auto completion = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
    completion(+[](const detail::MockDispatch& packet) {
        launches.push_back({packet.local, packet.groups, packet.shared_field,
                            packet.arguments[0].bytes.size(), packet.air_data});
    });
    const auto before = readStats();
    for (bool setShape : {false, true}) {
        auto command = [queue commandBuffer];
        auto encoder = [command computeCommandEncoder];
        require(command && encoder, "create imageblock metadata fixture");
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:buffer offset:0 atIndex:0];
        if (setShape)
            [encoder setImageblockWidth:4 height:8];
        [encoder dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [encoder endEncoding];
        finish(command);
        require(!command.error, "imageblock metadata refused a shader without imageblock storage");
    }
    completion(nullptr);
    const auto after = readStats();
    require(after.dispatches == before.dispatches + 2 && launches.size() == 2, "decode both test launches");
    require(launches[0].local == piano::a830::Size{4, 1, 1} && launches[0].groups == piano::a830::Size{2, 1, 1},
            "decode the fixture's launch dimensions");
    require(launches[0] == launches[1], "unused 4x8 shape changed the decoded compute launch");
}

} // namespace dm10Fixture

static void dm10(id<MTLDevice> device, char** argv)
{
    using namespace dm10Fixture;
    Diagnostics diagnostics;
    NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    std::unique_ptr<void, decltype(&dlclose)> plugin(
        dlopen(executable.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL), dlclose);
    require(plugin != nullptr, "find the loaded pure Direct bundle");
    // The accounting function is exported by the bundle with C++ linkage.
    const auto failures = reinterpret_cast<FailureCount>(dlsym(plugin.get(), "_ZN5piano6direct19total_failure_countEv"));
    require(failures != nullptr, "find the Direct refusal counter");

    auto queue = [device newCommandQueue];
    auto buffer = [device newBufferWithLength:4096 options:shared];
    auto tagged = [queue commandBuffer];
    require(queue && buffer.contents && tagged, "create Direct error-routing fixtures");
    const auto initial = failures();
    require([(id)tagged protectionOptions] == 0, "default protection metadata");
    [(id)tagged setProtectionOptions:0x100000003];
    require([(id)tagged protectionOptions] == 0x100000003, "nonzero protection metadata did not round-trip");
    [(id)tagged setProtectionOptions:0];
    require([(id)tagged protectionOptions] == 0 && failures() == initial, "reset protection metadata without refusal");

    auto render = library(device, argv[2]);
    auto compute = library(device, argv[3]);
    auto generic = library(device, argv[4]);
    auto vertex = [render newFunctionWithName:@"quad_vs"];
    NSError* error = nil;
    require(vertex && [compute newFunctionWithName:@"gb_background_blur"], "resolve render and compute fixture entries");
    require(![device newComputePipelineStateWithFunction:vertex error:&error] && error,
            "typed factory did not publish an error for a non-kernel function");
    auto pipeline = [device newComputePipelineStateWithFunction:[generic newFunctionWithName:@"generic_private"] error:&error];
    require(pipeline && !error, "typed factory did not clear the error on success");
    const auto beforeShape = failures();
    checkUnusedShape(queue, pipeline, buffer);
    require(failures() == beforeShape, "unused imageblock shape charged a refusal");
    memset(buffer.contents, 0x5a, buffer.length);

    auto presents = std::make_shared<std::atomic<unsigned>>(0);
    auto presentationDrained = dispatch_semaphore_create(0);
    __block __weak id sentinel = nil;
    Class drawableClass = objc_allocateClassPair(NSObject.class, "NAMHostDM10Drawable", 0);
    require(drawableClass && class_addMethod(drawableClass, @selector(present),
                imp_implementationWithBlock(^(id receiver) {
                    if (receiver == sentinel)
                        dispatch_semaphore_signal(presentationDrained);
                    else
                        presents->fetch_add(1);
                }),
                method_getTypeEncoding(class_getInstanceMethod(NAMTestDrawable.class, @selector(present)))),
            "create a drawable with a present counter");
    objc_registerClassPair(drawableClass);
    id<MTLDrawable> drawable = [[drawableClass alloc] init];

    const SEL synthetic = sel_registerName("pianoDM10UnknownCommand");
    checkFailure(queue, buffer, drawable, failures, synthetic, true, ^(id target) {
        require(![target methodSignatureForSelector:synthetic], "unknown SPI got a fabricated runtime signature");
        auto call = [NSInvocation invocationWithMethodSignature:[NSMethodSignature signatureWithObjCTypes:"v@:"]];
        call.target = target;
        call.selector = synthetic;
        [target forwardInvocation:call];
    });
    checkFailure(queue, buffer, drawable, failures, @selector(pianoMissingCommandEffect), true, ^(id target) {
        [(id<NAMHostMissingCommandEffect>)target pianoMissingCommandEffect];
    });
    checkFailure(queue, buffer, drawable, failures, @selector(resourceStateCommandEncoder), false, ^(id target) {
        require(![(id<MTLCommandBuffer>)target resourceStateCommandEncoder],
                "rejected command factory did not return an ABI-safe nil");
    });
    id<MTLDrawable> drain = [[drawableClass alloc] init];
    sentinel = drain;
    auto drainCommand = [queue commandBuffer];
    [drainCommand presentDrawable:drain];
    finish(drainCommand);
    require(dispatch_semaphore_wait(presentationDrained, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0 &&
            presents->load() == 0, "failed recording invoked its drawable before the presentation drain");

    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:8 height:8 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    auto texture = [device newTextureWithDescriptor:desc];
    require(texture && ![texture newSharedTextureHandle] && ![texture newSharedTextureHandle],
            "unsupported texture factory did not return nil");

    NSObject* detached = [NSClassFromString(@"NAMDirectObject") new];
    const SEL setter = sel_registerName("setPianoDM10UnknownState:");
    require(detached && ![detached methodSignatureForSelector:setter], "detached object's unknown setter signature");
    for (bool supplied : {false, true}) {
        bool raised = false;
        @try {
            if (supplied) {
                auto call = [NSInvocation invocationWithMethodSignature:
                    [NSMethodSignature signatureWithObjCTypes:"v@:Q"]];
                NSUInteger value = 1;
                call.target = detached;
                call.selector = setter;
                [call setArgument:&value atIndex:2];
                [detached forwardInvocation:call];
            } else {
                ((void (*)(id, SEL, NSUInteger))objc_msgSend)(detached, setter, 1);
            }
        } @catch (NSException* exception) {
            raised = [exception.name isEqualToString:NSInvalidArgumentException] &&
                [exception.reason containsString:NSStringFromSelector(setter)];
        }
        require(raised, "unknown detached setter did not raise NSInvalidArgumentException");
    }

    const auto log = diagnostics.missingSelectors();
    for (auto selector : {synthetic, @selector(pianoMissingCommandEffect), @selector(resourceStateCommandEncoder),
                          @selector(newSharedTextureHandle), setter})
        expectOnce(log, sel_getName(selector));
    require(log.find(" selector=protectionOptions\n") == std::string::npos &&
            log.find(" selector=setProtectionOptions:\n") == std::string::npos &&
            log.find(" selector=setImageblockWidth:height:\n") == std::string::npos,
            "typed protection or imageblock access entered missing-selector forwarding");
    puts("Direct error routing preserved first errors, refused one time per command and kept the same decoded launch");
}
