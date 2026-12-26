/* SPDX-License-Identifier: MIT */
// dm-221: Metal 4 render passes. The mock runs no shaders, so the reference is the same work through Metal 3, whose
// packets the other cases pin: every draw must reach the GPU with the same count, state registers and vertex function
// block. Here: a pass in one command buffer and the same pass split over three of one commit, state that a resumed part
// starts with, argument tables changed between draws, indexed and indirect draws by address, a pass with depth, and the
// mistakes that fail their commit and no other.
// Before: the device had no Metal 4 queue.

namespace dm221Fixture {

using dm195Fixture::PatchPacket;

struct Seen {
    std::vector<PatchPacket> draws;
    std::vector<dm114Fixture::IndirectPacket> indirect;
    unsigned renders = 0, resolves = 0, tiles = 0;
    uint64_t failures = 0;
};

uint64_t failures()
{
    static const auto count = [] {
        // The plug-in is loaded for the process; its own accounting is not exported to the default scope.
        for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
            const char* path = _dyld_get_image_name(i);
            if (!path || !std::string_view(path).ends_with("Contents/MacOS/NativeAdrenoMetal"))
                continue;
            if (void* plugin = dlopen(path, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL))
                if (void* found = dlsym(plugin, "_ZN5piano6direct19total_failure_countEv"))
                    return reinterpret_cast<uint64_t (*)()>(found);
        }
        return static_cast<uint64_t (*)()>(nullptr);
    }();
    require(count != nullptr, "dm221 find the Direct failure counter");
    return count();
}

template <class Fn>
Seen watch(bool indirect, Fn&& work)
{
    const size_t start = dm05Fixture::readTrace().size();
    const auto before = readStats();
    const uint64_t failed = failures();
    work();
    const auto after = readStats();
    Seen seen{.renders = after.renders - before.renders, .resolves = after.resolves - before.resolves,
              .tiles = after.tiles - before.tiles, .failures = failures() - failed};
    if (indirect)
        seen.indirect = dm114Fixture::indirectPacketsSince(start);
    else
        seen.draws = dm195Fixture::draws(start);
    return seen;
}

// Two runs of the same Metal 3 work differ in addresses and identities only; everything else must be Metal 4's too.
void same(const Seen& one, const Seen& two, const Seen& metal4, const char* what)
{
    const auto fail = [&](size_t draw, const std::string& how) {
        throw std::runtime_error(std::string("dm221 ") + what + ": draw " + std::to_string(draw) + " " + how);
    };
    require(!one.draws.empty() && one.draws.size() == two.draws.size(), "dm221 the reference is stable");
    if (metal4.draws.size() != one.draws.size())
        fail(metal4.draws.size(), "is the last, the reference has " + std::to_string(one.draws.size()));
    if (metal4.renders != one.renders || metal4.tiles != one.tiles || metal4.resolves != one.resolves)
        fail(0, "passes " + std::to_string(metal4.renders) + "/" + std::to_string(one.renders) + " tiles " +
                std::to_string(metal4.tiles) + "/" + std::to_string(one.tiles) + " resolves " +
                std::to_string(metal4.resolves) + "/" + std::to_string(one.resolves));
    for (size_t i = 0; i < one.draws.size(); ++i) {
        const auto &a = one.draws[i], &b = two.draws[i], &m = metal4.draws[i];
        if (std::tie(a.opcode, a.initiator, a.count, a.instances, a.first, a.baseInstance) !=
            std::tie(m.opcode, m.initiator, m.count, m.instances, m.first, m.baseInstance))
            fail(i, "has another packet");
        size_t noise = 0;
        for (const auto& [reg, value] : a.regs) {
            const auto again = b.regs.find(reg), here = m.regs.find(reg);
            if (again == b.regs.end() || again->second != value) {
                ++noise;
                continue;
            }
            if (here == m.regs.end() || here->second != value) {
                char text[96];
                std::snprintf(text, sizeof(text), "register 0x%x is 0x%x, not 0x%x", reg,
                              here == m.regs.end() ? 0u : here->second, value);
                fail(i, text);
            }
        }
        if (m.regs.size() != a.regs.size() || noise > a.regs.size() / 4)
            fail(i, "has other registers");
        if (a.vertex.size() != m.vertex.size())
            fail(i, "has another vertex block");
        for (size_t w = 0; w < a.vertex.size(); ++w)
            if (a.vertex[w] == b.vertex[w] && a.vertex[w] != m.vertex[w])
                fail(i, "vertex block word " + std::to_string(w));
    }
}

API_AVAILABLE_BEGIN(macos(26.0))

// One commit and its feedback.
struct Commit {
    NSError* __strong error = nil;
    unsigned feedbacks = 0;
};
Commit commit(id<MTL4CommandQueue> queue, std::vector<id<MTL4CommandBuffer>> buffers)
{
    auto result = std::make_shared<Commit>();
    auto done = dispatch_semaphore_create(0);
    auto* options = [MTL4CommitOptions new];
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        result->error = feedback.error;
        ++result->feedbacks;
        dispatch_semaphore_signal(done);
    }];
    std::vector<id<MTL4CommandBuffer> __unsafe_unretained> raw(buffers.begin(), buffers.end());
    [queue commit:raw.data() count:raw.size() options:options];
    require(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)), "dm221 a commit's feedback");
    return *result;
}
void ok(const Commit& commit, const char* what)
{
    if (commit.error || commit.feedbacks != 1)
        throw std::runtime_error(std::string("dm221 ") + what + ": " +
                                 (commit.error.localizedDescription.UTF8String ?: "feedback more than once"));
}

id<MTL4ArgumentTable> table(id<MTLDevice> device, NSUInteger buffers, NSUInteger textures, NSUInteger samplers, bool strides = false)
{
    auto* descriptor = [MTL4ArgumentTableDescriptor new];
    descriptor.maxBufferBindCount = buffers;
    descriptor.maxTextureBindCount = textures;
    descriptor.maxSamplerStateBindCount = samplers;
    descriptor.supportAttributeStrides = strides;
    NSError* error = nil;
    auto result = [device newArgumentTableWithDescriptor:descriptor error:&error];
    require(result != nil, error.localizedDescription.UTF8String ?: "dm221 argument table");
    return result;
}

API_AVAILABLE_END

} // namespace dm221Fixture

static void dm221(id<MTLDevice> device, char** argv)
{
    using namespace dm221Fixture;
    if (@available(macOS 26.0, *)) {
    id<MTL4CommandQueue> queue = [device respondsToSelector:@selector(newMTL4CommandQueue)] ? [device newMTL4CommandQueue] : nil;
    id<MTL4CommandAllocator> allocator = queue ? [device newCommandAllocator] : nil;
    id<MTL4CommandBuffer> first = queue ? [device newCommandBuffer] : nil;
    require(queue && allocator && first && queue.device == device, "dm221 the device makes Metal 4 command objects");

    auto shaders = library(device, argv[2]);
    auto textured = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, true);
    auto deep = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, true, false, false);
    const auto texture = [&](MTLPixelFormat format, MTLTextureUsage usage) {
        auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:128 height:96 mipmapped:NO];
        d.usage = usage;
        d.storageMode = MTLStorageModePrivate;
        return [device newTextureWithDescriptor:d];
    };
    auto target = texture(MTLPixelFormatBGRA8Unorm, MTLTextureUsageRenderTarget);
    auto depth = texture(MTLPixelFormatDepth32Float, MTLTextureUsageRenderTarget);
    id<MTLTexture> images[] = {texture(MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderRead),
                               texture(MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead)};
    auto* sampling = [MTLSamplerDescriptor new];
    sampling.supportArgumentBuffers = YES;
    auto sampler = [device newSamplerStateWithDescriptor:sampling];
    auto* tests = [MTLDepthStencilDescriptor new];
    tests.depthCompareFunction = MTLCompareFunctionLess;
    tests.depthWriteEnabled = YES;
    auto depthState = [device newDepthStencilStateWithDescriptor:tests];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto constants = [device newBufferWithLength:1024 options:shared];
    for (unsigned i = 0; i < 4; ++i)
        ((float*)constants.contents)[64 * i] = .1f * float(i);
    const std::array<uint16_t, 8> index{9, 9, 0, 1, 2, 2, 1, 0};
    auto indexes = [device newBufferWithBytes:index.data() length:sizeof(index) options:shared];

    auto* residency = [MTLResidencySetDescriptor new];
    auto set = [device newResidencySetWithDescriptor:residency error:nil];
    for (id<MTLAllocation> member in @[vertex, constants, indexes, images[0], images[1], target, depth])
        [set addAllocation:member];
    [set commit];
    [queue addResidencySet:set];

    const auto fill = [&](auto* pass, bool withDepth) {
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(.25, .5, .75, 1);
        if (withDepth) {
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.storeAction = MTLStoreActionDontCare;
            pass.depthAttachment.clearDepth = 1;
        }
        return pass;
    };
    const auto pass3 = [&](bool withDepth = false) { return fill([MTLRenderPassDescriptor renderPassDescriptor], withDepth); };
    const auto pass4 = [&](bool withDepth = false) { return fill([MTL4RenderPassDescriptor new], withDepth); };
    const MTLViewport small{8, 4, 64, 48, 0, 1}, whole{0, 0, 128, 96, 0, 1};
    const MTLScissorRect corner{8, 8, 40, 30}, all{0, 0, 128, 96};

    // --- One pass of three parts. Part 1 sets state that part 2 must not inherit; part 3 is indexed.
    const auto reference = [&] {
        auto commands = [[device newCommandQueue] commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass3()];
        [encoder setRenderPipelineState:textured];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        [encoder setFragmentSamplerState:sampler atIndex:0];
        for (unsigned draw = 0; draw < 4; ++draw) {
            [encoder setViewport:draw < 2 ? small : whole];
            [encoder setScissorRect:draw < 2 ? corner : all];
            [encoder setCullMode:draw < 2 ? MTLCullModeBack : MTLCullModeNone];
            [encoder setFrontFacingWinding:draw == 1 ? MTLWindingCounterClockwise : MTLWindingClockwise];
            [encoder setVertexBuffer:constants offset:256 * draw atIndex:1];
            [encoder setFragmentBuffer:constants offset:256 * draw atIndex:4];
            [encoder setFragmentTexture:images[draw & 1] atIndex:0];
            if (draw == 3)
                [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                                   indexBuffer:indexes indexBufferOffset:4 instanceCount:2 baseVertex:0 baseInstance:1];
            else
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 + draw baseInstance:draw];
        }
        [encoder endEncoding];
        finish(commands);
    };
    const auto one = watch(false, reference), two = watch(false, reference);
    require(one.renders == 1 && one.draws.size() == 4, "dm221 the reference is one pass of four draws");

    auto vertexTable = table(device, 2, 0, 0), fragmentTable = table(device, 5, 1, 1);
    [vertexTable setAddress:vertex.gpuAddress atIndex:0];
    [fragmentTable setSamplerState:sampler.gpuResourceID atIndex:0];
    const auto draw4 = [&](id<MTL4RenderCommandEncoder> encoder, unsigned draw) {
        [vertexTable setAddress:constants.gpuAddress + 256 * draw atIndex:1];
        [fragmentTable setAddress:constants.gpuAddress + 256 * draw atIndex:4];
        [fragmentTable setTexture:images[draw & 1].gpuResourceID atIndex:0];
        if (draw < 2) {
            [encoder setViewport:small];
            [encoder setScissorRect:corner];
            [encoder setCullMode:MTLCullModeBack];
            if (draw == 1)
                [encoder setFrontFacingWinding:MTLWindingCounterClockwise];
        } else if (draw == 2 && encoder.commandBuffer == first) {
            // The same encoder goes on: Metal 4 keeps its state.
            [encoder setViewport:whole];
            [encoder setScissorRect:all];
            [encoder setCullMode:MTLCullModeNone];
            [encoder setFrontFacingWinding:MTLWindingClockwise];
        }
        if (draw == 3)
            [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                               indexBuffer:indexes.gpuAddress + 4 indexBufferLength:12 instanceCount:2 baseVertex:0 baseInstance:1];
        else
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 + draw baseInstance:draw];
    };
    const auto start = [&](id<MTL4RenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:textured];
        [encoder setArgumentTable:vertexTable atStages:MTLRenderStageVertex];
        [encoder setArgumentTable:fragmentTable atStages:MTLRenderStageFragment];
    };
    const auto whole4 = watch(false, [&] {
        [first beginCommandBufferWithAllocator:allocator];
        auto encoder = [first renderCommandEncoderWithDescriptor:pass4()];
        start(encoder);
        for (unsigned draw = 0; draw < 4; ++draw)
            draw4(encoder, draw);
        [encoder endEncoding];
        [first endCommandBuffer];
        ok(commit(queue, {first}), "a pass in one command buffer");
    });
    same(one, two, whole4, "one command buffer");
    require(!whole4.failures, "dm221 nothing was reported for the plain pass");

    // The three parts, each in a command buffer of its own, begun in another order than they are committed.
    std::vector<id<MTL4CommandBuffer>> parts;
    std::vector<id<MTL4CommandAllocator>> allocators;
    for (unsigned i = 0; i < 3; ++i) {
        parts.push_back([device newCommandBuffer]);
        allocators.push_back([device newCommandAllocator]);
    }
    const auto encodeParts = [&](auto&& descriptorOf) {
        for (const unsigned i : {2u, 0u, 1u}) {
            [parts[i] beginCommandBufferWithAllocator:allocators[i]];
            const MTL4RenderEncoderOptions options = (i ? MTL4RenderEncoderOptionResuming : 0) | (i < 2 ? MTL4RenderEncoderOptionSuspending : 0);
            auto encoder = [parts[i] renderCommandEncoderWithDescriptor:descriptorOf(i) options:options];
            start(encoder);
            if (i == 0) {
                draw4(encoder, 0);
                draw4(encoder, 1);
            } else {
                draw4(encoder, i + 1);
            }
            [encoder endEncoding];
            [parts[i] endCommandBuffer];
        }
    };
    const auto split = watch(false, [&] {
        encodeParts([&](unsigned) { return pass4(); });
        ok(commit(queue, parts), "a pass over three command buffers");
    });
    same(one, two, split, "three command buffers");
    require(!split.failures, "dm221 nothing was reported for the split pass");

    // --- Mistakes in putting parts together fail that commit, and the queue goes on.
    const auto refused = [&](const char* what, NSString* reason, std::vector<id<MTL4CommandBuffer>> buffers) {
        const auto seen = watch(false, [&] {
            const auto result = commit(queue, std::move(buffers));
            if (result.feedbacks != 1 || ![result.error.localizedDescription containsString:reason])
                throw std::runtime_error(std::string("dm221 refuse ") + what + ": " +
                                         (result.error.localizedDescription.UTF8String ?: "no error"));
            require([result.error.domain isEqualToString:MTL4CommandQueueErrorDomain], "dm221 the queue's error domain");
        });
        if (!seen.draws.empty())
            throw std::runtime_error(std::string("dm221 refused, but drew: ") + what);
    };
    encodeParts([&](unsigned) { return pass4(); });
    refused("a pass without its end", @"ends with a suspended", {parts[0], parts[1]});
    refused("a pass without its start", @"not suspended", {parts[2]});
    encodeParts([&](unsigned i) { return pass4(i == 1); });
    refused("a part with other attachments", @"other attachments", parts);
    encodeParts([&](unsigned) { return pass4(); });
    [first beginCommandBufferWithAllocator:allocator];
    [[first computeCommandEncoder] endEncoding];
    [first endCommandBuffer];
    refused("work between the parts", @"does not resume it", {parts[0], first, parts[1], parts[2]});
    refused("command buffers used up by that commit", @"has not been begun", {parts[0]});
    [first beginCommandBufferWithAllocator:allocator];
    auto bare = [first renderCommandEncoderWithDescriptor:pass4()];
    [bare drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [bare endEncoding];
    [first endCommandBuffer];
    refused("a draw without a pipeline", @"without a render pipeline", {first});
    [first beginCommandBufferWithAllocator:allocator];
    bare = [first renderCommandEncoderWithDescriptor:pass4()];
    [first endCommandBuffer];
    [bare endEncoding];
    refused("an encoder left open", @"open encoder", {first});
    [first beginCommandBufferWithAllocator:allocator];
    bare = [first renderCommandEncoderWithDescriptor:pass4()];
    [bare setRenderPipelineState:textured];
    [bare drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                    indexBuffer:UINT64_C(0x7000000000) indexBufferLength:6];
    [bare endEncoding];
    [first endCommandBuffer];
    refused("indices at no buffer's address", @"no buffer has this address", {first});
    same(one, two, watch(false, [&] {
        encodeParts([&](unsigned) { return pass4(); });
        ok(commit(queue, parts), "the split pass after the refusals");
    }), "after the refusals");

    // --- Depth: a pipeline of the device's own methods, state of a depth pass, a barrier inside it.
    const auto deepReference = [&] {
        auto commands = [[device newCommandQueue] commandBuffer];
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass3(true)];
        [encoder setRenderPipelineState:deep];
        [encoder setDepthStencilState:depthState];
        [encoder setDepthBias:1 slopeScale:2 clamp:0];
        [encoder setTriangleFillMode:MTLTriangleFillModeLines];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(commands);
    };
    const auto deepOne = watch(false, deepReference), deepTwo = watch(false, deepReference);
    same(deepOne, deepTwo, watch(false, [&] {
        [first beginCommandBufferWithAllocator:allocator];
        auto encoder = [first renderCommandEncoderWithDescriptor:pass4(true)];
        [encoder setRenderPipelineState:deep];
        [encoder setDepthStencilState:depthState];
        [encoder setDepthBias:1 slopeScale:2 clamp:0];
        [encoder setTriangleFillMode:MTLTriangleFillModeLines];
        [encoder setArgumentTable:vertexTable atStages:MTLRenderStageVertex];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [first endCommandBuffer];
        ok(commit(queue, {first}), "a depth pass");
    }), "a depth pass");

    // --- A vertex layout whose stride the table gives.
    {
        auto* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [shaders newFunctionWithName:@"mesh_vs"];
        d.fragmentFunction = [shaders newFunctionWithName:@"flat_fs"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        auto* layout = [MTLVertexDescriptor new];
        layout.attributes[0].format = MTLVertexFormatFloat4;
        layout.attributes[3].format = MTLVertexFormatFloat2;
        layout.attributes[3].offset = 16;
        layout.layouts[0].stride = MTLBufferLayoutStrideDynamic;
        d.vertexDescriptor = layout;
        NSError* error = nil;
        auto dynamic = [device newRenderPipelineStateWithDescriptor:d error:&error];
        require(dynamic != nil, error.localizedDescription.UTF8String ?: "dm221 dynamic stride pipeline");
        auto strides = table(device, 1, 0, 0, true);
        const auto strided = [&] {
            auto commands = [[device newCommandQueue] commandBuffer];
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass3()];
            [encoder setRenderPipelineState:dynamic];
            for (const NSUInteger stride : {24, 48}) {
                [encoder setVertexBuffer:vertex offset:0 attributeStride:stride atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:1];
            }
            [encoder endEncoding];
            finish(commands);
        };
        const auto strideOne = watch(false, strided), strideTwo = watch(false, strided);
        same(strideOne, strideTwo, watch(false, [&] {
            [first beginCommandBufferWithAllocator:allocator];
            auto encoder = [first renderCommandEncoderWithDescriptor:pass4()];
            [encoder setRenderPipelineState:dynamic];
            [encoder setArgumentTable:strides atStages:MTLRenderStageVertex];
            for (const NSUInteger stride : {24, 48}) {
                [strides setAddress:vertex.gpuAddress attributeStride:stride atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:1];
            }
            [encoder endEncoding];
            [first endCommandBuffer];
            ok(commit(queue, {first}), "strides of the table");
        }), "strides of the table");
    }

    // --- Indirect draws by address: the records and the index range are the app's.
    dm114Fixture::Arguments records[2] = {{3, 1, 0, 0, 0}, {3, 2, 1, 0, 7}};
    auto arguments = [device newBufferWithBytes:records length:sizeof(records) options:shared];
    const auto indirect = watch(true, [&] {
        [first beginCommandBufferWithAllocator:allocator];
        auto encoder = [first renderCommandEncoderWithDescriptor:pass4()];
        start(encoder);
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:indexes.gpuAddress + 4
                     indexBufferLength:12 indirectBuffer:arguments.gpuAddress + 20];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:arguments.gpuAddress];
        [encoder endEncoding];
        [first endCommandBuffer];
        ok(commit(queue, {first}), "indirect draws");
    });
    require(indirect.indirect.size() == 2 && indirect.indirect[0].indexed && !indirect.indirect[1].indexed &&
            indirect.indirect[0].index_address == indexes.gpuAddress + 4 &&
            indirect.indirect[0].arguments_address == arguments.gpuAddress + 20 &&
            indirect.indirect[1].arguments_address == arguments.gpuAddress, "dm221 the indirect draws' addresses");
    for (const uint64_t address : {arguments.gpuAddress + 24, UINT64_C(0)}) {
        [first beginCommandBufferWithAllocator:allocator];
        auto encoder = [first renderCommandEncoderWithDescriptor:pass4()];
        start(encoder);
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:indexes.gpuAddress
                     indexBufferLength:12 indirectBuffer:address];
        [encoder endEncoding];
        [first endCommandBuffer];
        refused("an indirect record outside its buffer", address ? @"exceeds its buffer" : @"no buffer has this address", {first});
    }
    // Fewer indices than the draw counts: only those are read, and it is reported.
    const auto clamped = watch(false, [&] {
        [first beginCommandBufferWithAllocator:allocator];
        auto encoder = [first renderCommandEncoderWithDescriptor:pass4()];
        start(encoder);
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:600 indexType:MTLIndexTypeUInt16
                           indexBuffer:indexes.gpuAddress + 4 indexBufferLength:NSUIntegerMax];
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                           indexBuffer:indexes.gpuAddress + 4 indexBufferLength:6];
        [encoder endEncoding];
        [first endCommandBuffer];
        ok(commit(queue, {first}), "draws with too few indices");
    });
    require(clamped.draws.size() == 2 && clamped.draws[0].count == 6 && clamped.draws[1].count == 3 && clamped.failures == 2,
            "dm221 a draw reads no index past its range");
    } else {
        throw std::runtime_error("dm221 needs macOS 26");
    }
}
