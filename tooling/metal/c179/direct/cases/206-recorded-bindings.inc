/* SPDX-License-Identifier: MIT */
// dm-206: a command buffer tracks and compares a bound resource once (DirectCommandArena::Held), names what it recorded
// without a reference of its own, and reads a pass descriptor once. What must stay: every object of a pass lives until
// the command buffer retires and no longer; two command buffers recorded on two threads each keep their own use of one
// resource; a range the first bind did not cover is still tracked; and every encoder compares a resource with its own
// attachments, also from an earlier offset than before; and a pass draws into the level and slice it names.

static void dm206(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto plain = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto textured = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto queue = [device newCommandQueue], other = [device newCommandQueue];
    const auto image = [&](MTLTextureUsage usage) {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64
                                                                       height:32 mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = usage;
        return [device newTextureWithDescriptor:desc];
    };
    const auto pass = [](id<MTLTexture> target, MTLLoadAction load) {
        auto* desc = [MTLRenderPassDescriptor renderPassDescriptor];
        desc.colorAttachments[0].texture = target;
        desc.colorAttachments[0].loadAction = load;
        desc.colorAttachments[0].storeAction = MTLStoreActionStore;
        return desc;
    };
    auto target = image(MTLTextureUsageRenderTarget);
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    const std::array<float, 4> offset{0, 0, 0, 0};
    require(plain && textured && queue && other && target && vertex, "dm206 fixture");

    // Commands held by an event until `open`: what they track stays visible in isComplete.
    struct Gate {
        id<MTLSharedEvent> event;
        id<MTLCommandBuffer> commands;
        void open() { event.signaledValue = 1; [commands waitUntilCompleted]; }
    };
    const auto gated = [&](id<MTLCommandQueue> on) {
        Gate gate{[device newSharedEvent], [on commandBuffer]};
        [gate.commands encodeWaitForEvent:gate.event value:1];
        return gate;
    };
    const auto pending = [](id<MTLResource> resource) {
        return !((BOOL (*)(id, SEL))objc_msgSend)(resource, sel_registerName("isComplete"));
    };

    // 1. The client drops everything once it is recorded; the pass's attachments and bindings live until it retires.
    {
        std::vector<std::pair<const char*, __weak id>> objects;
        Gate gate;
        @autoreleasepool {
            gate = gated(queue);
            auto color = image(MTLTextureUsageRenderTarget), sampled = image(MTLTextureUsageShaderRead);
            auto bound = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
            auto index = [device newBufferWithBytes:indices.data() length:sizeof(indices) options:shared];
            auto declared = [device newBufferWithLength:256 options:shared];
            auto* state = [MTLSamplerDescriptor new];
            state.lodMaxClamp = 3;
            auto sampler = [device newSamplerStateWithDescriptor:state];
            auto enc = [gate.commands renderCommandEncoderWithDescriptor:pass(color, MTLLoadActionClear)];
            [enc setRenderPipelineState:textured];
            [enc setVertexBuffer:bound offset:0 atIndex:0];
            [enc setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
            [enc setFragmentTexture:sampled atIndex:0];
            [enc setFragmentSamplerState:sampler atIndex:0];
            [enc useResource:declared usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                           indexBuffer:index indexBufferOffset:0];
            [enc endEncoding];
            objects = {{"attachment", color}, {"texture", sampled}, {"vertex buffer", bound}, {"index buffer", index},
                       {"declared buffer", declared}, {"sampler", sampler}};
        }
        const auto alive = [&](bool expected, const char* when) {
            for (const auto& [name, object] : objects)
                @autoreleasepool {
                    require((object != nil) == expected, (std::string("dm206 the ") + name + " " + when).c_str());
                }
        };
        alive(true, "lives after the client dropped it");
        const auto before = readStats();
        @autoreleasepool {
            [gate.commands commit];
        }
        alive(true, "lives while the command buffer waits");
        @autoreleasepool {
            gate.open();
            require(gate.commands.status == MTLCommandBufferStatusCompleted && !gate.commands.error &&
                        readStats().draws > before.draws, "dm206 the pass draws with what the client dropped");
        }
        alive(false, "goes with the retired command buffer");
    }

    // 2. One buffer and one texture in two command buffers recorded at once on two threads: the first to complete does
    // not take the other's use with it, whichever that is.
    auto sampled = image(MTLTextureUsageShaderRead);
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    for (unsigned first = 0; first < 2; ++first) {
        auto one = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
        std::array<Gate, 2> gates{gated(queue), gated(other)};
        std::array<id<MTLTexture>, 2> targets{image(MTLTextureUsageRenderTarget), image(MTLTextureUsageRenderTarget)};
        const auto record = [&](unsigned side) {
            @autoreleasepool {
                for (unsigned repeat = 0; repeat < 50; ++repeat) {
                    auto enc = [gates[side].commands
                        renderCommandEncoderWithDescriptor:pass(targets[side], MTLLoadActionClear)];
                    [enc setRenderPipelineState:textured];
                    for (unsigned draw = 0; draw < 4; ++draw) {
                        [enc setVertexBuffer:one offset:0 atIndex:0];
                        [enc setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
                        [enc setFragmentTexture:sampled atIndex:0];
                        [enc setFragmentSamplerState:sampler atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [enc endEncoding];
                }
                [gates[side].commands commit];
            }
        };
        std::thread aside([&] { record(1); });
        record(0);
        aside.join();
        require(pending(one) && pending(sampled), "dm206 both command buffers use the resources");
        gates[first].open();
        require(pending(one) && pending(sampled), "dm206 the other command buffer still uses the resources");
        gates[1 - first].open();
        require(!pending(one) && !pending(sampled), "dm206 no command buffer uses the resources");
        for (const auto& gate : gates)
            require(gate.commands.status == MTLCommandBufferStatusCompleted && !gate.commands.error, "dm206 both complete");
    }

    // 3. Ranges the first use did not cover: a second index range behind the first, and a bind before the one tracked.
    // A linear texture on part of the buffer shows whether that part is in use.
    {
        constexpr NSUInteger part = 64 * 4 * 32;
        auto whole = [device newBufferWithLength:3 * part options:shared];
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64
                                                                       height:32 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        std::array<id<MTLTexture>, 3> parts;
        for (NSUInteger i = 0; i < parts.size(); ++i)
            parts[i] = [whole newTextureWithDescriptor:desc offset:i * part bytesPerRow:256];
        const auto uses = [&](void (^record)(id<MTLRenderCommandEncoder>)) {
            auto gate = gated(queue);
            auto enc = [gate.commands renderCommandEncoderWithDescriptor:pass(target, MTLLoadActionClear)];
            [enc setRenderPipelineState:plain];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            record(enc);
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [gate.commands commit];
            unsigned used = 0;
            for (unsigned i = 0; i < parts.size(); ++i)
                used |= unsigned(pending(parts[i])) << i;
            gate.open();
            require(gate.commands.status == MTLCommandBufferStatusCompleted && !gate.commands.error, "dm206 parts complete");
            return used;
        };
        const auto indexed = [&](id<MTLRenderCommandEncoder> enc, NSUInteger at) {
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                           indexBuffer:whole indexBufferOffset:at];
        };
        require(uses(^(id<MTLRenderCommandEncoder> enc) { indexed(enc, 0); }) == 1, "dm206 indices use their own range");
        require(uses(^(id<MTLRenderCommandEncoder> enc) { indexed(enc, 0); indexed(enc, 2 * part); }) == 5,
                "dm206 a second index range is tracked");
        require(uses(^(id<MTLRenderCommandEncoder> enc) { [enc setVertexBuffer:whole offset:part atIndex:2]; }) == 6,
                "dm206 a bind uses the rest of the buffer");
        require(uses(^(id<MTLRenderCommandEncoder> enc) {
                    [enc setVertexBuffer:whole offset:part atIndex:2];
                    [enc setVertexBufferOffset:0 atIndex:2];
                }) == 7, "dm206 an earlier offset is tracked");
    }

    // 4. Two imports of the same host pages, the attachment a texture on one: a pass that binds the other over the
    // attachment does not continue the pass before it, wherever the command buffer bound the buffer before.
    const size_t page = vm_page_size, tail = 2 * page;
    void* pages = mmap(nullptr, 3 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(pages != MAP_FAILED, "dm206 mmap");
    @autoreleasepool {
        auto backing = [device newBufferWithBytesNoCopy:pages length:tail options:shared deallocator:nil];
        auto alias = [device newBufferWithBytesNoCopy:pages length:3 * page options:shared deallocator:nil];
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64
                                                                       height:32 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageRenderTarget;
        auto drawn = [backing newTextureWithDescriptor:desc offset:0 bytesPerRow:256];
        require(drawn && alias && alias.gpuAddress != backing.gpuAddress, "dm206 two imports of the same pages");
        constexpr NSUInteger none = NSUIntegerMax;
        // Passes on `target` and `drawn`, each with the offsets it binds the alias at.
        struct Step { bool drawn; std::array<NSUInteger, 2> at; };
        const auto passes = [&](std::initializer_list<Step> steps) {
            const auto before = readStats();
            auto commands = [queue commandBuffer];
            id<MTLTexture> last = nil;
            for (const auto& step : steps) {
                id<MTLTexture> to = step.drawn ? drawn : target;
                auto enc = [commands renderCommandEncoderWithDescriptor:
                    pass(to, last == to ? MTLLoadActionLoad : MTLLoadActionClear)];
                last = to;
                [enc setRenderPipelineState:plain];
                [enc setVertexBuffer:vertex offset:0 atIndex:0];
                for (const NSUInteger at : step.at)
                    if (at != none)
                        [enc setFragmentBuffer:alias offset:at atIndex:1];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            finish(commands);
            return readStats().renders - before.renders;
        };
        const Step clean{true, {none, none}}, over{true, {0, none}};
        require(passes({clean, clean}) == 1, "dm206 two passes on one attachment merge");
        require(passes({clean, {true, {tail, none}}}) == 1, "dm206 a bind behind the attachment merges");
        require(passes({clean, over}) == 2, "dm206 a bind over the attachment keeps the boundary");
        require(passes({{false, {0, none}}, clean, over}) == 3, "dm206 a buffer bound in an earlier pass is compared again");
        require(passes({clean, {true, {tail, 0}}}) == 2, "dm206 an earlier offset of a bound buffer is compared");
    }
    munmap(pages, 3 * page);

    // 5. A texture keeps its first surface for the next pass; a pass on another level or slice draws there and only there.
    {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256
                                                                       height:256 mipmapped:NO];
        desc.textureType = MTLTextureType2DArray;
        desc.arrayLength = desc.mipmapLevelCount = 2;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        auto layered = [device newTextureWithDescriptor:desc];
        std::array<id<MTLTexture>, 4> parts;   // slice * 2 + level
        for (NSUInteger i = 0; i < parts.size(); ++i)
            parts[i] = [layered newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm textureType:MTLTextureType2D
                                                       levels:NSMakeRange(i % 2, 1) slices:NSMakeRange(i / 2, 1)];
        for (const NSUInteger drawn : {0, 1, 2, 3, 0}) {
            auto gate = gated(queue);
            auto* desc = pass(layered, MTLLoadActionClear);
            desc.colorAttachments[0].level = drawn % 2;
            desc.colorAttachments[0].slice = drawn / 2;
            [[gate.commands renderCommandEncoderWithDescriptor:desc] endEncoding];
            [gate.commands commit];
            for (NSUInteger i = 0; i < parts.size(); ++i)
                require(pending(parts[i]) == (i == drawn), "dm206 a pass draws into its own level and slice");
            gate.open();
            require(gate.commands.status == MTLCommandBufferStatusCompleted && !gate.commands.error, "dm206 levels complete");
        }
    }

    // 6. After endEncoding the encoder names no buffer of its command buffer.
    @autoreleasepool {
        id<MTLRenderCommandEncoder> ended;
        @autoreleasepool {
            auto dropped = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
            auto commands = [queue commandBuffer];
            ended = [commands renderCommandEncoderWithDescriptor:pass(target, MTLLoadActionClear)];
            [ended setRenderPipelineState:plain];
            [ended setVertexBuffer:dropped offset:0 atIndex:0];
            [ended drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [ended endEncoding];
            finish(commands);
        }
        [ended setVertexBufferOffset:16 atIndex:0];
    }
    std::printf("dm-206: recorded bindings OK\n");
}
