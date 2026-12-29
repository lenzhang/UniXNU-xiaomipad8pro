/* SPDX-License-Identifier: MIT */

// Mesh draws. This GPU has no mesh stage, so the object and mesh functions are compute kernels (direct-a830/air/air.rs) and the
// draw is an ordinary one: a vertex stage made from the mesh function reads the records its threadgroups wrote
// (direct-a830/gfx/air.rs). A pipeline without an object function dispatches the draw's mesh threadgroups and draws all of
// their primitives. Behind an object function, or with indirect arguments, a scan between the two dispatches adds up the mesh
// grids, takes the records' place in the command buffer's pool and writes the arguments of the mesh dispatch and of the draw.
//
// Every one of these dispatches runs in front of the pass, unless a barrier of the pass makes the object or mesh functions
// wait for its earlier draws: then the replay ends the pass there and goes on behind them, as for a tile function.
//
// Refused by name: vertex amplification of a mesh pipeline, mesh draws in indirect command buffers, functions that use buffer
// 29 or 30, and an object threadgroup that drawMeshThreads: leaves partial.

// The words of a draw's work buffer, which the translator's bind/mesh_scan.rs and lower/mesh/work.rs define.
struct DirectMeshWork {
    enum : uint32_t {
        objectGroups = 0, meshGroups = 1, dispatch = 3, draw = 6, slotWords = 10, groupWords = 11, groupVertices = 12,
        poolWords = 13, drawNumber = 14, row = 15, arguments = 16, objectDispatch = 18, objectArguments = 21, header = 22,
    };
    static constexpr uint32_t rowGroups = 65535;             // the most mesh threadgroups of a dispatch along x
    static constexpr NSUInteger gridTotal = (1u << 20) - 1;  // a mesh grid past this draws nothing (M5 Pro, by the translator's notes)
    static constexpr NSUInteger objectTotal = 1u << 29;
};

// What the mesh draws of a command buffer write: their work buffers, their records, and the status the scans leave.
// The buffers come from the device's idle ones and return there when the command buffer has retired.
struct DirectMeshMemory {
    static constexpr NSUInteger alignment = 256, smallest = 1 << 20, largestPool = 512u << 20, idleMost = 256u << 20;
    struct Chunk { __strong NAMDirectBuffer* buffer = nil; NSUInteger used = 0; };
    struct Range { __unsafe_unretained NAMDirectBuffer* buffer; NSUInteger offset; };
    // Several threads record the parts of a parallel render encoder.
    std::mutex mutex;
    struct Idle {
        std::mutex mutex;
        std::vector<NAMDirectBuffer*> buffers;
        NSUInteger bytes = 0;
        std::atomic<NSUInteger> pool{64u << 20};   // of the next command buffer; a shortage makes it larger
    };
    static Idle& idle()
    {
        [[clang::no_destroy]] static Idle idle;
        return idle;
    }

    ~DirectMeshMemory()
    {
        std::vector<NAMDirectBuffer*> dropped;
        auto& idle = DirectMeshMemory::idle();
        const std::lock_guard lock(idle.mutex);
        for (NAMDirectBuffer* buffer : taken) {
            if (idle.bytes + buffer.length <= idleMost) {
                idle.bytes += buffer.length;
                idle.buffers.push_back(buffer);
            } else {
                dropped.push_back(buffer);
            }
        }
    }

    NAMDirectBuffer* take(id<MTLDevice> device, NSUInteger length, bool shared)
    {
        const auto mode = shared ? MTLStorageModeShared : MTLStorageModePrivate;
        NAMDirectBuffer* buffer = nil;
        {
            auto& idle = DirectMeshMemory::idle();
            const std::lock_guard lock(idle.mutex);
            auto best = idle.buffers.end();
            for (auto it = idle.buffers.begin(); it != idle.buffers.end(); ++it)
                if ((*it).device == device && (*it).storageMode == mode && (*it).length >= length &&
                    (best == idle.buffers.end() || (*it).length < (*best).length))
                    best = it;
            // A pool does not go to a draw that needs a small part of one.
            if (best != idle.buffers.end() && (*best).length <= std::max(4 * length, smallest)) {
                buffer = *best;
                idle.bytes -= buffer.length;
                idle.buffers.erase(best);
            }
        }
        if (!buffer)
            buffer = (NAMDirectBuffer*)[device newBufferWithLength:length
                                                           options:shared ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate];
        if (!buffer)
            throw std::runtime_error("Direct mesh draw cannot allocate " + std::to_string(length) + " bytes");
        taken.push_back(buffer);
        return buffer;
    }
    Range place(id<MTLDevice> device, Chunk& chunk, NSUInteger bytes, bool shared)
    {
        if (!chunk.buffer || bytes > chunk.buffer.length - chunk.used)
            chunk = {take(device, std::max(bytes, smallest), shared), 0};
        const Range range{chunk.buffer, chunk.used};
        chunk.used = std::min((chunk.used + bytes + alignment - 1) & ~(alignment - 1), chunk.buffer.length);
        return range;
    }
    void preparePool(id<MTLDevice> device)
    {
        if (pool)
            return;
        status = place(device, work, statusBytes, true);
        std::memset(static_cast<std::byte*>(status.buffer.contents) + status.offset, 0, statusBytes);
        pool = take(device, idle().pool.load(std::memory_order_relaxed), false);
    }
    // What the scans say of the finished command buffer: nil, or why a mesh draw is missing. A grid that Metal itself
    // discards is no error.
    NSString* failure()
    {
        if (!pool)
            return nil;
        std::array<uint32_t, statusBytes / 4> words;
        std::memcpy(words.data(), static_cast<const std::byte*>(status.buffer.contents) + status.offset, sizeof(words));
        if (words[0] & (1u << 5)) {
            // The cursor counts the records that did not fit too.
            const NSUInteger wanted = std::max<NSUInteger>(NSUInteger(words[3]) * 4, 2 * pool.length);
            auto& next = idle().pool;
            auto now = next.load(std::memory_order_relaxed);
            while (now < std::min(wanted, largestPool) &&
                   !next.compare_exchange_weak(now, std::min(wanted, largestPool), std::memory_order_relaxed)) {}
            return [NSString stringWithFormat:@"Direct mesh draw %u needs records for %u mesh threadgroups past the pool's %lu bytes",
                    words[4], words[6], (unsigned long)pool.length];
        }
        if (words[0] & (1u << 9))
            return @"Direct mesh draw has an object grid past the GPU's limits";
        return nil;
    }

    static constexpr size_t statusBytes = 32;
    std::vector<NAMDirectBuffer*> taken;
    Chunk work, records;
    __strong NAMDirectBuffer* pool = nil;
    Range status{};
    uint32_t draws = 0;
};
static std::shared_ptr<DirectMeshMemory> directNewMeshMemory() { return std::make_shared<DirectMeshMemory>(); }
static NSString* directMeshFailure(DirectMeshMemory& memory) { return memory.failure(); }

// The scan, or the pass that reads the object grid of an indirect draw: a pipeline with one variant and no function.
@interface NAMDirectMeshPass : NAMDirectComputePipeline
@property(nonatomic) native::Pipeline program;
@end
@implementation NAMDirectMeshPass
- (native::Pipeline)variant:(native::Size)local fullThreadgroups:(bool)fullThreadgroups
{
    (void)local;
    (void)fullThreadgroups;
    return self.program;
}
@end
static NAMDirectMeshPass* directMeshPass(id<MTLDevice> device, bool objectArguments)
{
    [[clang::no_destroy]] static std::mutex mutex;
    [[clang::no_destroy]] static std::array<NAMDirectMeshPass*, 2> passes;
    const std::lock_guard lock(mutex);
    auto& pass = passes[objectArguments];
    if (!pass) {
        std::vector<uint32_t> words;
        const auto take = +[](void* out, const uint32_t* first, size_t count) {
            static_cast<std::vector<uint32_t>*>(out)->assign(first, first + count);
        };
        if (!piano_direct_mesh_pass(objectArguments, &words, take))
            throw std::runtime_error("Direct mesh scan is missing");
        auto* made = [NAMDirectMeshPass new];
        made.device = device;
        made.program = gDirectDeviceState->backend->compute->compile(words, "main");
        pass = made;
    }
    return pass;
}

@implementation NAMDirectMeshPipeline
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return gridMost; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return mesh.maxTotalThreadsPerThreadgroup; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return object.maxTotalThreadsPerThreadgroup; }
- (NSUInteger)meshThreadExecutionWidth { return mesh.threadExecutionWidth; }
- (NSUInteger)objectThreadExecutionWidth { return object.threadExecutionWidth; }
- (MTLSize)requiredThreadsPerMeshThreadgroup { return meshThreads; }
- (MTLSize)requiredThreadsPerObjectThreadgroup { return objectThreads; }
@end

struct DirectMeshState {
    using Bind = void (^)(id<MTLComputeCommandEncoder>);
    // What a binding call set, by argument kind and index: a buffer's offset may be set after it.
    enum Kind { Buffer, Offset, Texture, Sampler, Threadgroup };
    using Bindings = std::map<std::pair<Kind, NSUInteger>, Bind>;
    enum Stage : unsigned { Object, Mesh };
    struct Draw {
        NAMDirectMeshPipeline* pipeline;
        std::array<std::shared_ptr<const Bindings>, 2> bindings;
        DirectMeshMemory::Range work, records;
        MTLSize objects, meshes;               // threadgroups; the meshes' only without a scan
        MTLSize objectThreads, meshThreads;
        id<MTLBuffer> indirect;
        NSUInteger indirectOffset;
        NSUInteger viewports;
        bool scanned;
    };
    // The draws whose dispatches run together: in front of the pass, or at `entry` in it. A barrier between object and
    // mesh functions alone starts a new phase.
    struct Batch {
        DirectTileEntry* entry = nullptr;
        std::vector<std::vector<Draw>> phases{1};
    };
    std::array<std::shared_ptr<Bindings>, 2> bindings{std::make_shared<Bindings>(), std::make_shared<Bindings>()};
    std::array<std::vector<Bind>, 2> resources;
    std::vector<Batch> batches{1};
    std::vector<std::unique_ptr<DirectAddedPasses>> work;   // of the batches in the pass, for the replay
};

@implementation NAMDirectRenderEncoder (Mesh)
- (DirectMeshState&)meshState __attribute__((objc_direct))
{
    if (!mesh)
        mesh = std::make_shared<DirectMeshState>();
    return *mesh;
}
- (void)bindMesh:(DirectMeshState::Stage)stage kind:(DirectMeshState::Kind)kind index:(NSUInteger)index
            call:(DirectMeshState::Bind)call __attribute__((objc_direct))
{
    if (self.ended) {
        [self fail:@"Direct render encoder already ended"];
        return;
    }
    // The draws so far keep the table they were recorded with.
    auto& table = [self meshState].bindings[stage];
    if (table.use_count() > 1)
        table = std::make_shared<DirectMeshState::Bindings>(*table);
    if (kind == DirectMeshState::Buffer)
        table->erase({DirectMeshState::Offset, index});
    (*table)[{kind, index}] = call;
}
- (void)setMeshStage:(DirectMeshState::Stage)stage bytes:(const void*)bytes length:(NSUInteger)length index:(NSUInteger)index
    __attribute__((objc_direct))
{
    NSData* copy = bytes && length ? piano::a830::copy_mapped_data(bytes, length) : nil;
    [self bindMesh:stage kind:DirectMeshState::Buffer index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setBytes:copy.bytes length:copy.length atIndex:index];
    }];
}
- (void)setMeshStage:(DirectMeshState::Stage)stage buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index
    __attribute__((objc_direct))
{
    [self bindMesh:stage kind:DirectMeshState::Buffer index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setBuffer:buffer offset:offset atIndex:index];
    }];
}
- (void)setMeshStage:(DirectMeshState::Stage)stage bufferOffset:(NSUInteger)offset index:(NSUInteger)index __attribute__((objc_direct))
{
    [self bindMesh:stage kind:DirectMeshState::Offset index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setBufferOffset:offset atIndex:index];
    }];
}
- (void)setMeshStage:(DirectMeshState::Stage)stage texture:(id<MTLTexture>)texture index:(NSUInteger)index __attribute__((objc_direct))
{
    [self bindMesh:stage kind:DirectMeshState::Texture index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setTexture:texture atIndex:index];
    }];
}
- (void)setMeshStage:(DirectMeshState::Stage)stage sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index
    __attribute__((objc_direct))
{
    [self bindMesh:stage kind:DirectMeshState::Sampler index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setSamplerState:sampler atIndex:index];
    }];
}
- (void)setMeshStage:(DirectMeshState::Stage)stage sampler:(id<MTLSamplerState>)sampler lodMinClamp:(float)min
         lodMaxClamp:(float)max index:(NSUInteger)index __attribute__((objc_direct))
{
    [self bindMesh:stage kind:DirectMeshState::Sampler index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setSamplerState:sampler lodMinClamp:min lodMaxClamp:max atIndex:index];
    }];
}

#define DIRECT_MESH_STAGE(Name, stage) \
- (void)set##Name##Bytes:(const void*)bytes length:(NSUInteger)length atIndex:(NSUInteger)index \
{ [self setMeshStage:stage bytes:bytes length:length index:index]; } \
- (void)set##Name##Buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index \
{ [self setMeshStage:stage buffer:buffer offset:offset index:index]; } \
- (void)set##Name##BufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index \
{ [self setMeshStage:stage bufferOffset:offset index:index]; } \
- (void)set##Name##Buffers:(const id<MTLBuffer> __unsafe_unretained[])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range \
{ \
    for (NSUInteger i = 0; i < range.length; ++i) \
        [self setMeshStage:stage buffer:buffers[i] offset:offsets[i] index:range.location + i]; \
} \
- (void)set##Name##Texture:(id<MTLTexture>)texture atIndex:(NSUInteger)index \
{ [self setMeshStage:stage texture:texture index:index]; } \
- (void)set##Name##Textures:(const id<MTLTexture> __unsafe_unretained[])textures withRange:(NSRange)range \
{ \
    for (NSUInteger i = 0; i < range.length; ++i) \
        [self setMeshStage:stage texture:textures[i] index:range.location + i]; \
} \
- (void)set##Name##SamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index \
{ [self setMeshStage:stage sampler:sampler index:index]; } \
- (void)set##Name##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])samplers withRange:(NSRange)range \
{ \
    for (NSUInteger i = 0; i < range.length; ++i) \
        [self setMeshStage:stage sampler:samplers[i] index:range.location + i]; \
} \
- (void)set##Name##SamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)min lodMaxClamp:(float)max atIndex:(NSUInteger)index \
{ [self setMeshStage:stage sampler:sampler lodMinClamp:min lodMaxClamp:max index:index]; } \
- (void)set##Name##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained[])samplers lodMinClamps:(const float[])mins \
                    lodMaxClamps:(const float[])maxs withRange:(NSRange)range \
{ \
    for (NSUInteger i = 0; i < range.length; ++i) \
        [self setMeshStage:stage sampler:samplers[i] lodMinClamp:mins[i] lodMaxClamp:maxs[i] index:range.location + i]; \
}
DIRECT_MESH_STAGE(Object, DirectMeshState::Object)
DIRECT_MESH_STAGE(Mesh, DirectMeshState::Mesh)
#undef DIRECT_MESH_STAGE

- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    [self bindMesh:DirectMeshState::Object kind:DirectMeshState::Threadgroup index:index call:^(id<MTLComputeCommandEncoder> compute) {
        [compute setThreadgroupMemoryLength:length atIndex:index];
    }];
}

// The draw of the vertex stage, whose slots 29 and 30 take the records and the work buffer for it alone.
- (void)drawMeshRecords:(const DirectMeshState::Draw&)draw vertices:(NSUInteger)vertices __attribute__((objc_direct))
{
    const std::array slots{native::mesh_records_slot, native::mesh_work_slot};
    const std::array ranges{draw.records, draw.work};
    const auto* bound = &_state.buffers.now[0];
    const std::array before{bound[slots[0]], bound[slots[1]]};
    const bool muted = std::exchange(_recordMute, true);
    for (size_t i = 0; i < slots.size(); ++i)
        [self setBuffer:ranges[i].buffer offset:ranges[i].offset index:slots[i] stage:0];
    static constexpr std::array primitives{MTLPrimitiveTypePoint, MTLPrimitiveTypeLine, MTLPrimitiveTypeTriangle};
    const auto primitive = primitives[draw.pipeline->mesh.computeInfo.corners - 1];
    if (draw.scanned)
        [self drawPrimitives:primitive indirectBuffer:draw.work.buffer
            indirectBufferOffset:draw.work.offset + 4 * DirectMeshWork::draw];
    else
        [self drawPrimitives:primitive vertexStart:0 vertexCount:vertices];
    for (size_t i = 0; i < slots.size(); ++i)
        _state.buffers.set(slots[i], before[i]);
    _state.touched |= DirectBindingState;
    _recordMute = muted;
}

// `groups` counts the first stage's threadgroups, which `indirect` holds instead for an indirect draw.
- (void)drawMesh:(MTLSize)groups indirect:(id<MTLBuffer>)indirect offset:(NSUInteger)offset
   objectThreads:(MTLSize)objectThreads meshThreads:(MTLSize)meshThreads __attribute__((objc_direct))
{
    try {
        if (![self recordArena])
            return;
        using Work = DirectMeshWork;
        auto* pipeline = (NAMDirectMeshPipeline*)_state.pipeline.now.pipeline;
        if (![pipeline isKindOfClass:NAMDirectMeshPipeline.class])
            throw std::invalid_argument("Direct mesh draw has no mesh pipeline");
        const auto& meshInfo = pipeline->mesh.computeInfo;
        const auto count = [](MTLSize size) { return __uint128_t(size.width) * size.height * size.depth; };
        const auto total = indirect ? 0 : count(groups);
        if (!indirect && !total)
            return;
        if (!count(meshThreads) || (pipeline->object && !count(objectThreads)))
            throw std::invalid_argument("Direct mesh draw has an empty threadgroup");
        if (indirect) {
            verifyObject((NAMDirectObject*)indirect, NAMDirectBuffer.class, self.device);
            if (offset % 4 || offset > indirect.length || 12 > indirect.length - offset)
                throw std::out_of_range("Direct indirect mesh draw arguments exceed their buffer or are misaligned");
        } else if (pipeline->object ? total > Work::objectTotal
                                    : total > Work::gridTotal || std::max({groups.width, groups.height, groups.depth}) > Work::rowGroups) {
            return;   // Metal draws nothing
        }

        auto& state = [self meshState];
        auto& memory = [_commandBuffer meshMemory];
        DirectMeshState::Draw draw{.pipeline = pipeline, .bindings = {state.bindings[0], state.bindings[1]},
            .objects = groups, .objectThreads = objectThreads, .meshThreads = meshThreads, .indirect = indirect,
            .indirectOffset = offset, .viewports = std::max<NSUInteger>(_state.viewports.count, 1),
            .scanned = indirect || pipeline->object};
        std::unique_lock lock(memory.mutex);
        const NSUInteger slot = 4 + std::max(meshInfo.payload_words, pipeline->object ? pipeline->object.computeInfo.payload_words : 0);
        // The slots of an indirect draw's object threadgroups are in the pool, where a pass reserves them.
        const NSUInteger objects = !pipeline->object ? 1 : indirect ? 0 : NSUInteger(total);
        const __uint128_t words = Work::header + __uint128_t(objects) * (slot + 1) + 1;
        const NSUInteger vertices = NSUInteger(meshInfo.primitives) * meshInfo.corners;
        if (words * 4 > DirectMeshMemory::largestPool)
            throw std::length_error("Direct mesh draw has too many object threadgroups");
        draw.work = memory.place(self.device, memory.work, NSUInteger(words) * 4, true);
        std::vector<uint32_t> header(Work::header + (pipeline->object ? 0 : slot + 2));
        header[Work::objectGroups] = uint32_t(objects);
        header[Work::slotWords] = uint32_t(slot);
        header[Work::groupWords] = meshInfo.group_words;
        header[Work::groupVertices] = uint32_t(vertices);
        header[Work::row] = Work::rowGroups;
        header[Work::drawNumber] = memory.draws++;
        const NSUInteger drawn = draw.scanned ? 0 : NSUInteger(total);
        if (draw.scanned) {
            memory.preparePool(self.device);
            draw.records = {memory.pool, 0};
            header[Work::poolWords] = uint32_t(memory.pool.length / 4);
            if (indirect)
                header[pipeline->object ? Work::objectArguments : Work::arguments] =
                    uint32_t(offset % DirectMeshMemory::alignment / 4 + 1);
        } else {
            const __uint128_t bytes = std::max<__uint128_t>(__uint128_t(drawn) * meshInfo.group_words * 4, 16);
            if (bytes > DirectMeshMemory::largestPool || drawn * vertices > UINT32_MAX)
                throw std::length_error("Direct mesh draw needs more records than a buffer holds");
            draw.records = memory.place(self.device, memory.records, NSUInteger(bytes), false);
            draw.meshes = MTLSizeMake(std::min<NSUInteger>(drawn, Work::rowGroups), (drawn + Work::rowGroups - 1) / Work::rowGroups, 1);
            header[Work::meshGroups] = uint32_t(drawn);
            const std::array launch{uint32_t(draw.meshes.width), uint32_t(draw.meshes.height), 1u, uint32_t(drawn * vertices), 1u};
            std::ranges::copy(launch, header.begin() + Work::dispatch);
            // The one slot holds the grid; the offsets behind it are 0 and the total.
            const std::array grid{uint32_t(groups.width), uint32_t(groups.height), uint32_t(groups.depth)};
            std::ranges::copy(grid, header.begin() + Work::header);
            header.back() = uint32_t(drawn);
        }
        std::memcpy(static_cast<std::byte*>(draw.work.buffer.contents) + draw.work.offset, header.data(), header.size() * 4);
        lock.unlock();
        [self drawMeshRecords:draw vertices:drawn * vertices];
        state.batches.back().phases.back().push_back(std::move(draw));
    } catch (const std::exception& error) {
        [self fail:@(error.what()) accounting:piano::direct::FailureReason::command_buffer_failed detail:"op=drawMeshThreadgroups"];
    }
}
- (void)drawMeshThreadgroups:(MTLSize)groups threadsPerObjectThreadgroup:(MTLSize)objectThreads
   threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
    [self drawMesh:groups indirect:nil offset:0 objectThreads:objectThreads meshThreads:meshThreads];
}
- (void)drawMeshThreads:(MTLSize)threads threadsPerObjectThreadgroup:(MTLSize)objectThreads
    threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
    auto* pipeline = (NAMDirectMeshPipeline*)_state.pipeline.now.pipeline;
    const bool object = [pipeline isKindOfClass:NAMDirectMeshPipeline.class] && pipeline->object;
    const auto local = object ? objectThreads : meshThreads;
    if (!local.width || !local.height || !local.depth) {
        [self fail:@"Direct mesh draw has an empty threadgroup"];
        return;
    }
    // A mesh function runs whole threadgroups (the translator's notes of the M5 Pro); a partial object threadgroup is not implemented.
    if (object && (threads.width % local.width || threads.height % local.height || threads.depth % local.depth)) {
        [self fail:@"unsupported Direct mesh draw with a partial object threadgroup"];
        return;
    }
    const auto over = [](NSUInteger n, NSUInteger d) { return n / d + (n % d != 0); };
    [self drawMesh:MTLSizeMake(over(threads.width, local.width), over(threads.height, local.height), over(threads.depth, local.depth))
          indirect:nil offset:0 objectThreads:objectThreads meshThreads:meshThreads];
}
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
                   threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
    if (!indirect) {
        [self fail:@"missing Direct indirect mesh draw arguments"];
        return;
    }
    [self drawMesh:MTLSizeMake(0, 0, 0) indirect:indirect offset:offset objectThreads:objectThreads meshThreads:meshThreads];
}

// The dispatches of one phase, each stage in an encoder of its own.
- (void)recordMeshPhase:(const std::vector<DirectMeshState::Draw>&)draws __attribute__((objc_direct))
{
    if (draws.empty())
        return;
    __unsafe_unretained NAMDirectCommandBuffer* commands = _commandBuffer;
    const auto& state = *mesh;
    auto& memory = [commands meshMemory];
    const auto count = [&](bool objectArguments, const auto& takes) {
        NAMDirectComputeEncoder* compute = nil;
        for (const auto& draw : draws) {
            if (!takes(draw))
                continue;
            if (compute)
                [compute memoryBarrierWithScope:MTLBarrierScopeBuffers];   // each moves the pool's cursor
            else
                compute = (NAMDirectComputeEncoder*)[commands computeCommandEncoder];
            [compute setComputePipelineState:directMeshPass(self.device, objectArguments)];
            [compute setBuffer:draw.work.buffer offset:draw.work.offset atIndex:0];
            [compute setBuffer:memory.status.buffer offset:memory.status.offset atIndex:1];
            [compute setBuffer:draw.indirect ?: draw.work.buffer
                        offset:draw.indirect ? draw.indirectOffset - draw.indirectOffset % DirectMeshMemory::alignment : draw.work.offset
                       atIndex:2];
            [compute setBuffer:memory.pool offset:0 atIndex:3];
            [compute dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(objectArguments ? 1 : 64, 1, 1)];
        }
        [compute memoryBarrierWithScope:MTLBarrierScopeBuffers];
        [compute endEncoding];
    };
    const auto run = [&](DirectMeshState::Stage stage) {
        NAMDirectComputeEncoder* compute = nil;
        const DirectMeshState::Bindings* bound = nullptr;
        for (const auto& draw : draws) {
            NAMDirectComputePipeline* kernel = stage == DirectMeshState::Object ? draw.pipeline->object : draw.pipeline->mesh;
            if (!kernel)
                continue;
            if (!compute) {
                compute = (NAMDirectComputeEncoder*)[commands computeCommandEncoder];
                for (const auto& bind : state.resources[stage])
                    bind(compute);
            }
            if (bound != draw.bindings[stage].get()) {
                bound = draw.bindings[stage].get();
                for (const auto& [place, bind] : *bound)
                    bind(compute);
            }
            [compute setBuffer:draw.records.buffer offset:draw.records.offset atIndex:native::mesh_records_slot];
            [compute setBuffer:draw.work.buffer offset:draw.work.offset atIndex:native::mesh_work_slot];
            [compute setComputePipelineState:kernel];
            [compute setRenderArea:{renderLayers, draw.viewports}];
            const auto threads = stage == DirectMeshState::Object ? draw.objectThreads : draw.meshThreads;
            const auto launch = [&](uint32_t word) {
                [compute dispatchThreadgroupsWithIndirectBuffer:draw.work.buffer indirectBufferOffset:draw.work.offset + 4 * word
                                           threadsPerThreadgroup:threads];
            };
            if (stage == DirectMeshState::Object && draw.indirect)
                launch(DirectMeshWork::objectDispatch);
            else if (stage == DirectMeshState::Object)
                [compute dispatchThreadgroups:draw.objects threadsPerThreadgroup:threads];
            else if (draw.scanned)
                launch(DirectMeshWork::dispatch);
            else
                [compute dispatchThreadgroups:draw.meshes threadsPerThreadgroup:threads];
        }
        [compute memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
        [compute endEncoding];
    };
    count(true, [](const auto& draw) { return draw.indirect && draw.pipeline->object; });
    run(DirectMeshState::Object);
    count(false, [](const auto& draw) { return draw.scanned; });
    run(DirectMeshState::Mesh);
}
// Once the pass has all of its draws: what runs in front of it joins the command buffer, the rest its replay.
- (void)recordMeshWork
{
    if (!mesh)
        return;
    __unsafe_unretained NAMDirectCommandBuffer* commands = _commandBuffer;
    try {
        for (auto& batch : mesh->batches) {
            if (std::ranges::all_of(batch.phases, [](const auto& phase) { return phase.empty(); }) || commands.error)
                continue;
            const auto record = [&] {
                [commands recordConversions:^{
                    for (const auto& phase : batch.phases)
                        [self recordMeshPhase:phase];
                }];
            };
            if (!batch.entry) {
                record();
                continue;
            }
            auto work = std::make_unique<DirectAddedPasses>();
            @synchronized(commands) {
                *work = [commands addedPasses:[&] {
                    record();
                    [commands flushCompute];
                }];
            }
            batch.entry->work = mesh->work.emplace_back(std::move(work)).get();
            readsAttachment = true;   // the pass before this one ends first
        }
    } catch (const std::exception& error) {
        [self fail:@(error.what()) accounting:piano::direct::FailureReason::command_buffer_failed detail:"op=drawMeshThreadgroups"];
    }
    mesh->batches.clear();
}
// Object and mesh functions behind this call wait for the stages `after`.
- (void)meshBarrierAfter:(MTLRenderStages)after
{
    if (_ended || !_recordedDraws)
        return;
    auto& state = [self meshState];
    if (!(after & ~(MTLRenderStageObject | MTLRenderStageMesh))) {
        state.batches.back().phases.emplace_back();
        return;
    }
    auto* entry = _arena->make<DirectTileEntry>();
    [self append:entry];
    state.batches.push_back({entry});
}
@end

static void directMeshResource(__unsafe_unretained NAMDirectRenderEncoder* encoder, id resource, MTLResourceUsage usage, bool heap,
                               MTLRenderStages stages)
{
    const DirectMeshState::Bind use = ^(id<MTLComputeCommandEncoder> compute) {
        if (heap)
            [compute useHeap:resource];
        else
            [compute useResource:resource usage:usage];
    };
    auto& state = [encoder meshState];
    if (stages & MTLRenderStageObject)
        state.resources[DirectMeshState::Object].push_back(use);
    if (stages & MTLRenderStageMesh)
        state.resources[DirectMeshState::Mesh].push_back(use);
}
// A part's mesh draws, behind those the pass has.
static void directTakeMesh(__unsafe_unretained NAMDirectRenderEncoder* encoder, __unsafe_unretained NAMDirectRenderEncoder* part)
{
    if (!part->mesh)
        return;
    auto& ours = [encoder meshState];
    auto& theirs = *part->mesh;
    // The part's first draws wait for nothing of its own; at the place of our last batch they may start later than needed.
    auto& first = theirs.batches.front().phases;
    std::ranges::move(first, std::back_inserter(ours.batches.back().phases));
    std::move(theirs.batches.begin() + 1, theirs.batches.end(), std::back_inserter(ours.batches));
    for (size_t stage = 0; stage < 2; ++stage)
        std::ranges::move(theirs.resources[stage], std::back_inserter(ours.resources[stage]));
    part->mesh.reset();
}
