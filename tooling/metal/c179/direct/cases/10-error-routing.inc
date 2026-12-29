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

void expectOnce(std::string_view log, id target, SEL selector)
{
    const auto pattern = " class=" + std::string(object_getClassName(target)) +
        " selector=" + sel_getName(selector) + "\n";
    const auto first = log.find(pattern);
    require(first != std::string_view::npos && log.find(pattern, first + pattern.size()) == std::string_view::npos,
            ("expected one missing-selector diagnostic for" + pattern).c_str());
}

using FailureCount = uint64_t (*)() noexcept;

void checkFallthrough(id object, FailureCount failures)
{
    id<NAMHostMissingSelector> target = object;
    require(class_addProtocol(object_getClass(target), @protocol(NAMHostMissingSelector)),
            "declare the host's missing selectors");
    for (unsigned repeat = 0; repeat < 2; ++repeat) {
        const auto count = failures();
        [target pianoMissingDebugMarker:@"missing marker"];
        require(failures() == count + 1, "void selector fallthrough was not counted once");
        require([target pianoMissingOperation:17] == 0 && failures() == count + 2,
                "non-void selector did not return zero and count once");
        require([target pianoMissingCommandValue] == 0 && failures() == count + 3,
                "optional informational query did not return zero and count once");
    }
}

id<MTLRenderCommandEncoder> checkFailure(id<MTLCommandQueue> queue, id<MTLBuffer> buffer, id<MTLTexture> texture,
                                        id<MTLDrawable> drawable, FailureCount failures)
{
    const auto before = readStats();
    auto gate = [queue commandBuffer];
    [gate enqueue];
    auto command = [queue commandBuffer];
    auto blit = [command blitCommandEncoder];
    require(gate && command && blit, "create queue reservation and failure fixtures");
    [blit fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:0x23];
    [blit endEncoding];

    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [command renderCommandEncoderWithDescriptor:pass];
    MTLDrawPrimitivesIndirectArguments args{3, 1, 0, 0};
    auto indirect = [queue.device newBufferWithBytes:&args length:sizeof(args) options:shared];
    require(encoder && indirect && !command.error, "create the missing indirect draw fixture");
    encoder.label = @"dm10 indirect draw";
    [command presentDrawable:drawable];
    // A draw the encoder does not answer (the mesh indirect draw; the plain indirect draws
    // are dm-114's): its selector reaches the base class's missing-selector path.
    const SEL selector = @selector(drawMeshThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:);
    require(![encoder respondsToSelector:selector], "the mesh indirect draw must enter selector forwarding");
    const auto count = failures();
    [encoder drawMeshThreadgroupsWithIndirectBuffer:indirect indirectBufferOffset:0
            threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
    NSError* first = command.error;
    require(first && [first.domain isEqualToString:MTLCommandBufferErrorDomain] &&
            [first.localizedDescription containsString:NSStringFromSelector(selector)] &&
            [first.localizedDescription containsString:encoder.label],
            "first command error needs its domain, selector and label");
    [encoder drawMeshThreadgroupsWithIndirectBuffer:indirect indirectBufferOffset:0
            threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)];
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
    return encoder;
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

    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:8 height:8 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    auto texture = [device newTextureWithDescriptor:desc];
    require(texture != nil, "create the Direct texture fixture");
    auto completed = [queue commandBuffer];
    auto encoder = [completed blitCommandEncoder];
    require(completed && encoder, "create the optional selector recording");
    const auto beforeMarkers = failures();
    completed.label = @"dm10 command buffer";
    encoder.label = @"dm10 encoder";
    [completed pushDebugGroup:@"command group"];
    [encoder pushDebugGroup:@"encoder group"];
    [encoder insertDebugSignpost:@"before unsupported call"];
    [encoder popDebugGroup];
    [completed popDebugGroup];
    require(failures() == beforeMarkers && !completed.error && [encoder.label isEqualToString:@"dm10 encoder"] &&
            [completed.label isEqualToString:@"dm10 command buffer"], "debug markers or labels charged a refusal");
    for (id target : {id(device), id(texture), id(encoder), id(completed)})
        checkFallthrough(target, failures);

    const SEL synthetic = sel_registerName("pianoDM10UnknownCommand");
    require(![(NSObject*)encoder methodSignatureForSelector:synthetic], "unknown SPI got a fabricated runtime signature");
    auto call = [NSInvocation invocationWithMethodSignature:[NSMethodSignature signatureWithObjCTypes:"v@:"]];
    call.target = encoder;
    call.selector = synthetic;
    const auto beforeUnknown = failures();
    [(NSObject*)encoder forwardInvocation:call];
    require(failures() == beforeUnknown + 1 && !completed.error, "unclassified selector failed the recording");
    [encoder endEncoding];
    require(![completed resourceStateCommandEncoder] && failures() == beforeUnknown + 2,
            "missing command factory must return nil and count one refusal");
    NSError* factoryError = completed.error;
    require(factoryError && [factoryError.domain isEqualToString:MTLCommandBufferErrorDomain] &&
            [factoryError.localizedDescription isEqualToString:@"Unsupported Direct command resourceStateCommandEncoder"],
            "missing command factory fails the recording by name");
    [completed commit];
    [completed waitUntilCompleted];
    require(completed.status == MTLCommandBufferStatusError && completed.error &&
            [completed.error.domain isEqualToString:factoryError.domain] &&
            [completed.error.localizedDescription isEqualToString:factoryError.localizedDescription],
            "a missing marker, unknown operation or missing encoder failed the command buffer by name");

    require(![texture newSharedTextureHandle] && ![texture newSharedTextureHandle],
            "unsupported texture factory did not return nil");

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

    auto failedEncoder = checkFailure(queue, buffer, texture, drawable, failures);
    id<MTLDrawable> drain = [[drawableClass alloc] init];
    sentinel = drain;
    auto drainCommand = [queue commandBuffer];
    [drainCommand presentDrawable:drain];
    finish(drainCommand);
    require(dispatch_semaphore_wait(presentationDrained, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0 &&
            presents->load() == 0, "failed recording invoked its drawable before the presentation drain");

    NSObject* detached = [NSClassFromString(@"NAMDirectObject") new];
    const SEL setter = sel_registerName("setPianoDM10UnknownState:");
    require(detached && ![detached methodSignatureForSelector:setter], "detached object's unknown setter signature");
    auto setterCall = [NSInvocation invocationWithMethodSignature:[NSMethodSignature signatureWithObjCTypes:"v@:Q"]];
    NSUInteger value = 1;
    setterCall.target = detached;
    setterCall.selector = setter;
    [setterCall setArgument:&value atIndex:2];
    const auto beforeSetter = failures();
    [detached forwardInvocation:setterCall];
    require(failures() == beforeSetter + 1, "unknown detached setter did not fall through once");

    const auto log = diagnostics.missingSelectors();
    for (id target : {id(device), id(texture), id(encoder), id(completed)}) {
        for (SEL selector : {@selector(pianoMissingDebugMarker:), @selector(pianoMissingOperation:),
                             @selector(pianoMissingCommandValue)})
            expectOnce(log, target, selector);
    }
    expectOnce(log, encoder, synthetic);
    expectOnce(log, completed, @selector(resourceStateCommandEncoder));
    expectOnce(log, texture, @selector(newSharedTextureHandle));
    expectOnce(log, detached, setter);
    expectOnce(log, failedEncoder,
               @selector(drawMeshThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:));
    require(log.find(" selector=protectionOptions\n") == std::string::npos &&
            log.find(" selector=setProtectionOptions:\n") == std::string::npos &&
            log.find(" selector=setImageblockWidth:height:\n") == std::string::npos,
            "typed protection or imageblock access entered missing-selector forwarding");
    puts("Direct forwarding counted missing selectors, preserved the first write error and kept the same decoded launch");
}
