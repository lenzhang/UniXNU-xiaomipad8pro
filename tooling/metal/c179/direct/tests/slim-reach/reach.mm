/* SPDX-License-Identifier: MIT */
// What argument buffers reach, once per declaration and commit. The frontend is real: its device, textures, heaps,
// residency sets, encoders and commit. The engine is the few calls below, which count what they are asked for. Each
// dispatch's table is compared with one made here by asking every texture about its memory.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"

extern "C" void piano_render_set_metal_residency_stats(decltype(&directMetalResidencyStats)) {}
thread_local render::RenderResidencyScope* render::RenderResidencyScope::active_ = nullptr;
bool render::RuntimeTrace::any_heap_capturing() { return false; }

namespace piano::a830::render {
namespace detail {
struct Allocation {
    std::span<std::byte> bytes;
    void* owner;
    void (*release)(void*);
    ~Allocation()
    {
        if (release)
            release(owner);
        else
            std::free(bytes.data());
    }
};
struct Device {
    static RenderBuffer import(std::span<std::byte> bytes, void* owner, void (*release)(void*))
    {
        return RenderBuffer(std::make_shared<Allocation>(bytes, owner, release));
    }
};
} // namespace detail
uint64_t RenderBuffer::size() const noexcept { return allocation_ ? allocation_->bytes.size() : 0; }
uint64_t RenderBuffer::gpu_address() const noexcept { return allocation_ ? uint64_t(allocation_->bytes.data()) : 0; }
std::span<std::byte> RenderBuffer::contents() const noexcept
{
    return allocation_ ? allocation_->bytes : std::span<std::byte>();
}
// No kernel: the display presenter asks for a mode when the device opens, and is told there is none.
struct NoKernel : a830::detail::Transport {
    IOReturn call(unsigned, const void*, size_t, void*, size_t*) override { return kIOReturnUnsupported; }
    IOReturn map_cpu(unsigned, bool, uintptr_t&, size_t&) override { return kIOReturnUnsupported; }
    IOReturn unmap_cpu(unsigned, uintptr_t) override { return kIOReturnUnsupported; }
};
MetalBackend::MetalBackend(mach_port_t) : transport(std::make_shared<NoKernel>()) {}
MetalBackend::~MetalBackend() {}
} // namespace piano::a830::render

struct piano_render_buffer { render::RenderBuffer value; };
render::RenderBuffer render::unwrap(const piano_render_buffer* buffer)
{
    return buffer ? buffer->value : render::RenderBuffer{};
}

#include <functional>
#include <map>
#include <set>
#include <string>

namespace {
struct Work {
    uint64_t images = 0;    // descriptors made for the tables of kernels
    uint64_t ranges = 0;    // questions for the memory of a texture
    uint64_t samplers = 0;  // sampler descriptors read
};
std::atomic<uint64_t> imagesMade, rangesAsked, samplersRead;
Work work() { return {imagesMade.load(), rangesAsked.load(), samplersRead.load()}; }
Work since(const Work& w)
{
    const auto now = work();
    return {now.images - w.images, now.ranges - w.ranges, now.samplers - w.samplers};
}
} // namespace

namespace piano::a830 {
namespace detail {
struct Slice { uint64_t address; size_t bytes; };
struct Program { unsigned lookups; bool writes; };
struct ImageLayout {};
struct EngineState {
    static Buffer buffer(uint64_t address, size_t bytes) { return Buffer(std::make_shared<Slice>(Slice{address, bytes})); }
    static Texture2D texture(Buffer buffer) { return Texture2D(std::move(buffer), nullptr); }
    static uint64_t address(const Texture2D& texture) { return texture.buffer_.slice_->address; }
    static Pipeline pipeline(unsigned lookups, bool writes)
    { return Pipeline(std::make_shared<Program>(Program{lookups, writes})); }
};
} // namespace detail
Pipeline::Pipeline(std::shared_ptr<detail::Program> program) : program_(std::move(program)) {}
Buffer::Buffer(std::shared_ptr<detail::Slice> slice) : slice_(std::move(slice)) {}
Texture2D::Texture2D(Buffer buffer, std::shared_ptr<const detail::ImageLayout> layout)
    : buffer_(std::move(buffer)), layout_(std::move(layout)) {}
Engine::Engine(mach_port_t, IovaWindow) {}
uint32_t sampler_word(const Sampler& sampler) { return uint32_t(sampler.min_filter) << 2 | uint32_t(sampler.mag_filter); }
Engine::~Engine() {}
Texture2D Engine::borrow_texture_2d(PixelFormat, const NativeAdrenoDirectImage& image, Buffer, const tex::TextureLayout*,
                                    const std::byte*)
{
    ++imagesMade;
    return detail::EngineState::texture(detail::EngineState::buffer(image.address, image.bytes));
}
uint64_t Buffer::gpu_address() const { return slice_->address; }
size_t Buffer::size() const { return slice_->bytes; }
Buffer Buffer::borrowed_view(size_t offset, size_t length, std::shared_ptr<const void>) const
{ return detail::EngineState::buffer(slice_->address + offset, length); }
bool Pipeline::uses_argument_table(unsigned table) const { return program_->lookups >> table & 1; }
bool Pipeline::writes_argument_images() const { return program_->writes; }
bool Pipeline::uses_texture(unsigned) const { return false; }
bool Pipeline::uses_sampler(unsigned) const { return false; }
uint32_t Pipeline::buffer_mask() const { return 0; }
namespace tex {
decltype(pack_sampler(0, false, nullptr, true)) pack_sampler(uint32_t, bool, const Sampler*, bool) { return {}; }
} // namespace tex
namespace render {
Buffer RenderBuffer::compute_binding(Engine&, bool, bool) const { return a830::detail::EngineState::buffer(gpu_address(), size()); }
RenderBuffer RenderBuffer::suballocate(uint64_t offset, uint64_t length, std::shared_ptr<const void> lease) const
{
    auto held = std::make_shared<std::pair<RenderBuffer, std::shared_ptr<const void>>>(*this, std::move(lease));
    auto part = detail::Device::import(contents().subspan(offset, length), new auto(held),
                                       [](void* owner) { delete static_cast<decltype(held)*>(owner); });
    return part;
}
bool RenderBuffer::is_imported() const noexcept { return false; }
size_t DirectRenderEngine::max_buffer_length() const { return size_t(1) << 32; }
DirectRenderEngine& unwrap(piano_render_engine*)
{
    alignas(DirectRenderEngine) static std::byte none[sizeof(DirectRenderEngine)];   // the calls above use none of it
    return *reinterpret_cast<DirectRenderEngine*>(none);
}
bool DirectRenderEngine::lost() const { return false; }
std::optional<Blit> DirectRenderEngine::stage_a8(SampledTexture&) { return std::nullopt; }
static std::array<std::shared_ptr<const IndirectResources>, 2> replayed;
void set_indirect_resources(piano_render_encoder*, unsigned stage, std::shared_ptr<const IndirectResources> arguments)
{ replayed.at(stage) = std::move(arguments); }
} // namespace render
} // namespace piano::a830

static render::RenderBuffer pages(size_t bytes)
{
    void* memory;
    if (posix_memalign(&memory, 16384, bytes))
        throw std::bad_alloc();
    std::memset(memory, 0, bytes);
    return render::detail::Device::import({static_cast<std::byte*>(memory), bytes}, nullptr, nullptr);
}
render::RenderBuffer render::DirectRenderEngine::allocate(size_t bytes) { return pages(bytes); }
extern "C" int piano_render_buffer_allocate(piano_render_engine*, size_t bytes, piano_render_buffer** out)
{
    *out = new piano_render_buffer{pages(bytes)};
    return PIANO_RENDER_OK;
}
extern "C" uint32_t piano_argument_texture_flags(uint32_t) { return 0; }
piano_render_buffer* render::wrap(RenderBuffer buffer) { return new piano_render_buffer{std::move(buffer)}; }
extern "C" void piano_render_buffer_destroy(piano_render_buffer* buffer) { delete buffer; }
extern "C" void* piano_render_buffer_contents(piano_render_buffer* buffer) { return buffer->value.contents().data(); }

using State = native::detail::EngineState;

static DirectArgumentHandles handles;   // the places of the statistics
@interface ReachPipeline : NAMDirectComputePipeline
@property(nonatomic) unsigned lookups;
@property(nonatomic) BOOL writes;
@end
@implementation ReachPipeline
- (native::Pipeline)variant:(native::Size)local fullThreadgroups:(bool)full { return State::pipeline(_lookups, _writes); }
- (std::shared_ptr<const DirectArgumentHandles>)argumentHandles { return std::make_shared<DirectArgumentHandles>(::handles); }
@end

// The commit is real, its tasks stay unrun.
@interface ReachCommand : NAMDirectCommandBuffer
@end
@implementation ReachCommand
- (DirectTaskResult)prepareTasksFrom:(NSUInteger)first { return {}; }
@end
@implementation NAMDirectCommandBuffer (Reach)
- (size_t)accesses { return _accesses.size(); }
- (std::shared_ptr<DirectComputeTask>)openTask { return _computeTask; }
- (size_t)leases { return _commandResidency->heapLeases.size(); }
@end

namespace {
unsigned checks, failures;
void check(bool ok, const std::string& what)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what.c_str());
    }
}
void same(uint64_t got, uint64_t want, const std::string& what)
{ check(got == want, what + ": " + std::to_string(got) + ", not " + std::to_string(want)); }
void atMost(uint64_t got, uint64_t most, const std::string& what)
{ check(got <= most, what + ": " + std::to_string(got) + ", more than " + std::to_string(most)); }

id<MTLDevice> device;

MTLTextureDescriptor* shape(MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint width:16 height:16 mipmapped:NO];
    desc.usage = usage;
    desc.storageMode = MTLStorageModeShared;
    return desc;
}
NAMDirectTexture* texture(MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite)
{
    auto* made = (NAMDirectTexture*)[device newTextureWithDescriptor:shape(usage)];
    if (!made.gpuResourceID._impl)
        std::exit(4);
    return made;
}
id<MTLResidencySet> residencySet(NSArray* members)
{
    id<MTLResidencySet> set = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
    for (id one in members)
        [set addAllocation:one];
    [set commit];
    return set;
}
ReachPipeline* kernel(unsigned lookups = 3, bool writes = false)
{
    auto* made = [ReachPipeline new];
    made.device = device;
    made.lookups = lookups;
    made.writes = writes;
    return made;
}
ReachCommand* command(id<MTLCommandQueue> queue)
{
    auto* cb = [ReachCommand new];
    cb.device = device;
    cb.queue = (NAMDirectQueue*)queue;
    return cb;
}
void dispatch(id<MTLComputeCommandEncoder> encoder, ReachPipeline* pipeline)
{
    [encoder setComputePipelineState:pipeline];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
}
using IDs = std::set<uint64_t>;
IDs imagesOf(const native::Engine::Batch::Dispatch& dispatch)
{
    IDs ids;
    for (const auto& image : dispatch.arguments->images)
        ids.insert(image.id);
    check(ids.size() == dispatch.arguments->images.size() &&
          std::ranges::is_sorted(dispatch.arguments->images, {}, &native::ArgumentResources::Image::id), "one row per ID, in order");
    return ids;
}
IDs samplersOf(const native::Engine::Batch::Dispatch& dispatch)
{
    IDs ids;
    for (const auto& state : dispatch.arguments->samplers)
        ids.insert(state.id);
    return ids;
}
IDs named(NSArray<NAMDirectTexture*>* textures)
{
    IDs ids;
    for (NAMDirectTexture* one in textures)
        ids.insert([one argumentID]);
    return ids;
}
// The textures of `live` that share memory with one of `allocations`, asked one by one.
IDs reachable(NSArray<NAMDirectTexture*>* live, NSArray* allocations)
{
    IDs ids;
    for (NAMDirectTexture* one in live)
        for (id allocation in allocations)
            if (one == allocation || (id)one.heap == allocation || [one directRange].overlaps(directAllocationRange(allocation)))
                ids.insert([one argumentID]);
    return ids;
}
size_t entries(const DirectComputeTask& task)
{
    std::set<const void*> tables;
    size_t count = 0;
    for (const auto& dispatch : task.batch.dispatches)
        if (tables.insert(dispatch.arguments.get()).second)
            count += dispatch.arguments->images.size();
    return count;
}
void commit(ReachCommand* cb)
{
    [cb commit];
    dispatch_sync(gDirectDeviceState->worker, ^{});
    if (cb.error)
        std::printf("error: %s\n", cb.error.localizedDescription.UTF8String);
}
void finish(ReachCommand* cb)
{
    dispatch_sync(gDirectDeviceState->worker, ^{
        [cb finishExecution];
        [cb.queue completedBuffer];
    });
    [cb waitUntilCompleted];
    dispatch_sync(gDirectDeviceState->cleanup, ^{});
}

// ---- work

constexpr unsigned many = 256, dispatches = 64, encoders = 32;

// One encoder declares a table's textures and dispatches again and again.
void repeated()
{
    @autoreleasepool {
        auto* queue = [device newCommandQueue];
        NSMutableArray* table = [NSMutableArray array];
        for (unsigned i = 0; i < many; ++i)
            [table addObject:texture()];
        auto* beside = texture();
        auto set = residencySet(@[beside]);
        auto* cb = command(queue);
        [cb useResidencySet:set];
        auto encoder = [cb computeCommandEncoder];
        for (id one in table)
            [encoder useResource:one usage:MTLResourceUsageRead];
        const size_t declared = [cb accesses];
        const auto before = work();
        const auto from = mach_absolute_time();
        for (unsigned i = 0; i < dispatches; ++i)
            dispatch(encoder, kernel());
        const auto recorded = mach_absolute_time();
        [encoder endEncoding];
        auto task = [cb openTask];
        const size_t accesses = [cb accesses] - declared;
        const auto between = mach_absolute_time();
        commit(cb);
        const auto to = mach_absolute_time();
        const auto cost = since(before);
        std::printf("repeated: %u textures, %u dispatches: descriptors %llu, table entries %zu, accesses %zu, ranges %llu, "
                    "record %.2f ms, commit %.2f ms\n", many, dispatches, cost.images, entries(*task), accesses, cost.ranges,
                    1e3 * native::detail::timing::mach_seconds(recorded - from), 1e3 * native::detail::timing::mach_seconds(to - between));
        same(task->batch.dispatches.size(), dispatches, "repeated: dispatches");
        const auto expected = reachable([table arrayByAddingObject:beside], [table arrayByAddingObject:beside]);
        for (const auto& one : task->batch.dispatches)
            check(imagesOf(one) == expected, "repeated: every dispatch finds the table and the set");
        atMost(cost.images, many + 1, "repeated: descriptors made once");
        atMost(entries(*task), many + 1, "repeated: one table kept");
        atMost(accesses, many, "repeated: a declaration is tracked once");
        check(gDirectDeviceState->pending([(NAMDirectTexture*)table[3] directRange], true), "repeated: a declared resource counts as written");
        check(!gDirectDeviceState->pending([beside directRange], true) && gDirectDeviceState->pending([beside directRange], false),
              "repeated: a texture of the set counts as read");
        finish(cb);
    }
}

// Many encoders and passes with equal declarations, beside a residency set and a heap.
void equal()
{
    @autoreleasepool {
        auto* queue = [device newCommandQueue];
        auto* desc = [MTLHeapDescriptor new];
        desc.size = 8 << 20;
        desc.storageMode = MTLStorageModeShared;
        id<MTLHeap> heap = [device newHeapWithDescriptor:desc];
        NSMutableArray* live = [NSMutableArray array];
        for (unsigned i = 0; i < 32; ++i) {
            auto* one = (NAMDirectTexture*)[heap newTextureWithDescriptor:shape()];
            (void)one.gpuResourceID;
            [live addObject:one];
        }
        NSMutableArray* bag = [NSMutableArray array];
        for (unsigned i = 0; i < many; ++i)
            [bag addObject:texture()];
        [live addObjectsFromArray:bag];
        auto* own = texture();
        [live addObject:own];
        auto* stray = texture();
        [live addObject:stray];
        [queue addResidencySet:residencySet(bag)];
        auto* cb = command(queue);
        std::vector<std::shared_ptr<DirectComputeTask>> tasks;
        for (unsigned i = 0; i < encoders; ++i) {
            auto encoder = [cb computeCommandEncoder];
            [encoder useHeap:heap];
            [encoder useResource:own usage:MTLResourceUsageRead];
            dispatch(encoder, kernel(3, i == 5));
            dispatch(encoder, kernel(1));
            [encoder endEncoding];
            tasks.push_back([cb openTask]);
        }
        NSMutableArray* sets = [NSMutableArray array];
        for (unsigned i = 0; i < encoders; ++i) {
            NSArray<NSMutableSet*>* declared = @[[NSMutableSet setWithObjects:heap, own, nil], [NSMutableSet setWithObjects:heap, own, nil]];
            [sets addObject:declared];
            [cb beginEncoder];
            [cb lookUp:DirectPassLookups{declared, {true, true}, {}, std::make_shared<DirectRenderLink>()}];
            [cb endEncoder:nil];
        }
        const auto before = work();
        const auto from = mach_absolute_time();
        commit(cb);
        const auto to = mach_absolute_time();
        const auto cost = since(before);
        std::set<const DirectComputeTask*> seen;
        size_t kept = 0, count = 0;
        const auto expected = reachable(live, [bag arrayByAddingObjectsFromArray:@[heap, own]]);
        check(!expected.contains([stray argumentID]) && expected.size() == many + 33, "equal: the oracle");
        std::set<const void*> tables;
        for (const auto& task : tasks)
            if (seen.insert(task.get()).second)
                for (const auto& one : task->batch.dispatches) {
                    ++count;
                    check(imagesOf(one) == expected, "equal: every dispatch finds the heap, the resource and the set");
                    if (tables.insert(one.arguments.get()).second)
                        kept += one.arguments->images.size();
                }
        same(count, 2 * encoders, "equal: dispatches");
        for (NSArray<NSMutableSet*>* declared in sets)
            for (NSMutableSet* stage in declared) {
                IDs ids;
                for (const auto& [name, one] : directNamedTextures(stage))
                    ids.insert(name);
                check(ids == expected, "equal: every stage finds them");
            }
        std::printf("equal: %u encoders, %u passes, %zu textures reached: descriptors %llu, table entries %zu, ranges %llu, commit %.2f ms\n",
                    encoders, encoders, expected.size() - 1, cost.images, kept, cost.ranges,
                    1e3 * native::detail::timing::mach_seconds(to - from));
        atMost(cost.images, 2 * expected.size(), "equal: descriptors made once for each kind of kernel");
        atMost(kept, 2 * expected.size(), "equal: one table kept for each kind of kernel");
        check(gDirectDeviceState->pending([(NAMDirectTexture*)bag[7] directRange], true), "equal: one kernel that stores makes it written");
        finish(cb);
    }
}

// ---- changes

void changes()
{
    @autoreleasepool {
        auto* queue = [device newCommandQueue];
        auto *first = texture(), *second = texture(), *late = (NAMDirectTexture*)[device newTextureWithDescriptor:shape()];
        auto* outside = texture();
        auto* pages = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        auto* overlay = shape();
        overlay.resourceOptions = pages.resourceOptions;
        auto* onPages = (NAMDirectTexture*)[pages newTextureWithDescriptor:overlay offset:0 bytesPerRow:256];
        (void)onPages.gpuResourceID;
        auto* view = (NAMDirectTexture*)[first newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
        auto set = residencySet(@[]);
        auto* cb = command(queue);
        [cb useResidencySet:set];
        auto encoder = [cb computeCommandEncoder];
        [encoder useResource:first usage:MTLResourceUsageRead];
        dispatch(encoder, kernel());
        [encoder useResource:second usage:MTLResourceUsageRead];   // between two dispatches
        dispatch(encoder, kernel());
        dispatch(encoder, kernel(2));                              // looks up no texture
        [encoder useResource:pages usage:MTLResourceUsageRead];
        dispatch(encoder, kernel());
        [encoder endEncoding];
        auto other = [cb computeCommandEncoder];
        dispatch(other, kernel());                                 // declares nothing
        [other endEncoding];
        auto task = [cb openTask];
        // All of this is before the commit.
        (void)view.gpuResourceID;
        (void)late.gpuResourceID;
        [set addAllocation:late];
        [set commit];
        commit(cb);
        [set addAllocation:outside];   // and this is after it
        [set commit];
        const auto& work = task->batch.dispatches;
        same(work.size(), 5, "changes: dispatches");
        check(imagesOf(work[0]) == named(@[first, view, late]), "changes: a view and a set of after the dispatch");
        check(imagesOf(work[1]) == named(@[first, view, second, late]), "changes: a declaration between dispatches");
        check(imagesOf(work[2]).empty(), "changes: a kernel that looks up no texture gets none");
        check(imagesOf(work[3]) == named(@[first, view, second, onPages, late]), "changes: a texture on a declared buffer");
        check(imagesOf(work[4]) == named(@[late]), "changes: another encoder has its own declarations");
        for (const auto& one : work)
            for (const auto& image : one.arguments->images)
                if (image.id == [view argumentID])
                    same(State::address(image.texture), [first directRange].gpu, "changes: the view's memory");
        finish(cb);

        // The next command buffer looks again.
        auto* next = command(queue);
        [next useResidencySet:set];
        encoder = [next computeCommandEncoder];
        [encoder useResource:first usage:MTLResourceUsageRead];
        dispatch(encoder, kernel());
        [encoder endEncoding];
        task = [next openTask];
        commit(next);
        check(imagesOf(task->batch.dispatches[0]) == named(@[first, view, late, outside]), "changes: the next commit sees the set as it is then");
        finish(next);
    }
}

NAMDirectSampler* sampler(MTLSamplerMinMagFilter filter)
{
    auto* desc = [MTLSamplerDescriptor new];
    desc.minFilter = filter;
    desc.supportArgumentBuffers = YES;
    return (NAMDirectSampler*)[device newSamplerStateWithDescriptor:desc];
}

void samplers()
{
    @autoreleasepool {
        auto* queue = [device newCommandQueue];
        auto* early = sampler(MTLSamplerMinMagFilterNearest);
        const uint64_t earlyID = early.gpuResourceID._impl;
        auto* cb = command(queue);
        auto encoder = [cb computeCommandEncoder];
        [encoder useResource:texture() usage:MTLResourceUsageRead];
        dispatch(encoder, kernel());
        auto* middle = sampler(MTLSamplerMinMagFilterLinear);
        const uint64_t middleID = middle.gpuResourceID._impl;
        const auto before = work();
        for (unsigned i = 0; i < 16; ++i)
            dispatch(encoder, kernel());
        uint64_t brief;
        @autoreleasepool {
            auto* gone = sampler(MTLSamplerMinMagFilterLinear);
            brief = gone.gpuResourceID._impl;
            dispatch(encoder, kernel());
        }
        [encoder endEncoding];
        auto task = [cb openTask];
        auto* last = sampler(MTLSamplerMinMagFilterNearest);
        const uint64_t lastID = last.gpuResourceID._impl;
        commit(cb);
        const auto& dispatched = task->batch.dispatches;
        std::set<uint32_t> slots;
        for (const auto& state : dispatched.back().arguments->samplers)
            slots.insert(uint32_t(state.id));
        same(slots.size(), dispatched.back().arguments->samplers.size(), "samplers: a slot is of one row");
        for (const auto& one : dispatched) {
            const auto ids = samplersOf(one);
            check(ids.contains(earlyID) && ids.contains(middleID), "samplers: made before or between the dispatches");
            check(ids.contains(lastID), "samplers: the ID was taken after the dispatch and before the commit");
        }
        check(samplersOf(dispatched.back()).contains(brief) || uint32_t(brief) == uint32_t(lastID),
              "samplers: one that was released before the commit");
        for (const auto& state : dispatched[1].arguments->samplers)
            if (state.id == middleID)
                check(state.sampler.min_filter == native::SamplerFilter::linear, "samplers: its state");
        std::printf("samplers: %zu dispatches, descriptors read %llu\n", dispatched.size(), since(before).samplers);
        atMost(since(before).samplers, 16, "samplers: read when one is new, not for each dispatch");
        finish(cb);
    }
}

// Copies are of one dispatch: the memory can change between two of them.
void staged()
{
    @autoreleasepool {
        auto* queue = [device newCommandQueue];
        auto* pages = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        auto* desc = shape(MTLTextureUsageShaderRead);
        desc.resourceOptions = pages.resourceOptions;
        NAMDirectTexture* narrow = nil;
        for (NSUInteger pitch = 64; pitch <= 256 && !narrow; pitch += 16) {
            auto* made = (NAMDirectTexture*)[pages newTextureWithDescriptor:desc offset:0 bytesPerRow:pitch];
            if (made && made->layout && made->layout->needs_linear_repack())
                narrow = made;
        }
        check(narrow != nil, "staged: a texture whose rows need a copy");
        if (!narrow)
            return;
        (void)narrow.gpuResourceID;
        auto* plain = texture();
        for (const bool reached : {false, true}) {
            const std::string how = reached ? " (through a set)" : " (declared)";
            auto* cb = command(queue);
            if (reached)
                [cb useResidencySet:residencySet(@[pages])];
            std::vector<std::shared_ptr<DirectComputeTask>> tasks;
            for (unsigned e = 0; e < 2; ++e) {
                auto encoder = [cb computeCommandEncoder];
                [encoder useResource:reached ? plain : narrow usage:MTLResourceUsageRead];
                for (unsigned i = 0; i < 3; ++i)
                    dispatch(encoder, kernel());
                [encoder endEncoding];
                if (auto task = [cb openTask]; task && reached && (tasks.empty() || tasks.back() != task))
                    tasks.push_back(task);
            }
            const auto before = work();
            commit(cb);
            if (!reached) {
                finish(cb);
                continue;
            }
            std::set<uint64_t> copies;
            unsigned count = 0;
            for (const auto& task : tasks) {
                check(std::ranges::is_sorted(task->uploads, {}, &DirectTextureUpload::dispatch), "staged: copies in order" + how);
                for (size_t i = 0; i < task->batch.dispatches.size(); ++i) {
                    const auto& one = task->batch.dispatches[i];
                    ++count;
                    check(imagesOf(one) == named(@[plain, narrow]), "staged: both textures" + how);
                    for (const auto& image : one.arguments->images)
                        if (image.id == [narrow argumentID]) {
                            const uint64_t at = State::address(image.texture);
                            copies.insert(at);
                            const auto upload = std::ranges::find(task->uploads, at, [](const auto& u) { return u.copy.destination.buffer.gpu_address(); });
                            check(upload != task->uploads.end() && upload->dispatch == i, "staged: filled for its own dispatch" + how);
                        }
                }
            }
            same(count, 6, "staged: dispatches" + how);
            same(copies.size(), 6, "staged: each dispatch reads a copy of its own" + how);
            same(since(before).images, reached ? 6 : 0, "staged: only the copies are made at the commit" + how);
            finish(cb);
        }
        // Declared: the encoder makes them.
        auto* cb = command(queue);
        auto encoder = [cb computeCommandEncoder];
        [encoder useResource:narrow usage:MTLResourceUsageRead];
        const auto before = work();
        for (unsigned i = 0; i < 3; ++i)
            dispatch(encoder, kernel());
        same(since(before).images, 3, "staged: each dispatch has a copy of a declared texture");
        [encoder endEncoding];
        commit(cb);
        finish(cb);
    }
}

// ---- lifetime

void lifetime()
{
    auto* queue = [device newCommandQueue];
    // The placement of a resource that lives between two dispatches is held until the command buffer retires.
    @autoreleasepool {
        auto* desc = [MTLHeapDescriptor new];
        desc.size = 1 << 20;
        desc.storageMode = MTLStorageModeShared;
        id<MTLHeap> heap = [device newHeapWithDescriptor:desc];
        auto* cb = command(queue);
        auto encoder = [cb computeCommandEncoder];
        [encoder useHeap:heap];
        dispatch(encoder, kernel());
        @autoreleasepool {
            auto* brief = (NAMDirectTexture*)[heap newTextureWithDescriptor:shape()];
            (void)brief.gpuResourceID;
            dispatch(encoder, kernel());
        }
        [encoder endEncoding];
        same([cb leases], 1, "lifetime: a placement made between two dispatches is held");
        check(heap.usedSize != 0, "lifetime: its range is not given out again");
        commit(cb);
        finish(cb);
        same(heap.usedSize, 0, "lifetime: the range is free after the command buffer");
    }
    for (const unsigned way : {0u, 1u, 2u}) {
        const std::string how = std::array{" (completed)", " (abandoned)", " (failed)"}[way];
        __weak NAMDirectTexture* declared;
        __weak NAMDirectTexture* reached;
        id<MTLComputeCommandEncoder> kept;   // the application still has the encoder
        id<MTLResidencySet> set = residencySet(@[]);
        ReachCommand* cb;
        @autoreleasepool {
            auto *one = texture(), *two = texture();
            declared = one;
            reached = two;
            [set addAllocation:two];
            [set commit];
            cb = command(queue);
            [cb useResidencySet:set];
            kept = [cb computeCommandEncoder];
            [kept useResource:one usage:MTLResourceUsageRead];
            for (unsigned i = 0; i < 3; ++i)
                dispatch(kept, kernel());
            if (way != 2)
                [kept endEncoding];   // a commit with an open encoder fails
            [set removeAllAllocations];
            [set commit];
            [set addAllocation:two];
            [set commit];
            if (way != 1)
                commit(cb);
            [set removeAllAllocations];
            [set commit];
        }
        if (way == 0) {
            @autoreleasepool { check(declared && reached, "lifetime: held until it is done" + how); }
        }
        @autoreleasepool {
            if (way != 1)
                finish(cb);
            cb = nil;
        }
        @autoreleasepool { check(!reached, "lifetime: nothing reached outlives it, though the encoder does" + how); }
        @autoreleasepool { kept = nil; }
        check(!declared, "lifetime: nothing declared outlives both" + how);
    }
}

// ---- the replay of a pass

void replay()
{
    @autoreleasepool {
        auto* held = sampler(MTLSamplerMinMagFilterLinear);
        (void)held.gpuResourceID;
        auto *one = texture(), *two = texture();
        const auto run = [&](NSSet* vertex, NSSet* fragment) {
            render::replayed = {};
            DirectRenderDiagState diag;
            directReplayArgumentResources(nullptr, @[[vertex mutableCopy], [fragment mutableCopy]], diag);
            for (unsigned stage = 0; stage < 2; ++stage) {
                IDs ids;
                for (const auto& image : render::replayed[stage]->images)
                    ids.insert(image.id);
                check(ids == named([stage ? fragment : vertex allObjects]), "replay: a stage finds its own declarations");
                check(!render::replayed[stage]->samplers.empty(), "replay: samplers");
                check(diag.lookups[stage] == render::replayed[stage], "replay: the statistics look in the same table");
            }
        };
        run([NSSet setWithObject:one], [NSSet setWithObject:two]);
        check(render::replayed[0] != render::replayed[1], "replay: two stages with different declarations");
        run([NSSet setWithObjects:one, two, nil], [NSSet setWithObject:two]);
        const auto before = work();
        for (unsigned i = 0; i < 8; ++i)
            run([NSSet setWithObjects:one, two, nil], [NSSet setWithObjects:two, one, nil]);
        check(render::replayed[0] == render::replayed[1], "replay: equal declarations share one table");
        same(since(before).samplers, 0, "replay: no sampler is described again");
        render::replayed = {};
    }
}

// A texture made as a render target only is one that shaders sample as well: the usage is advice.
void target()
{
    @autoreleasepool {
        auto* queue = [device newCommandQueue];
        auto* image = texture(MTLTextureUsageRenderTarget);
        auto* view = (NAMDirectTexture*)[image newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint
            textureType:MTLTextureType2DArray levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
        check(view.gpuResourceID._impl && view.gpuResourceID._impl != image.gpuResourceID._impl, "target: a view has an ID of its own");
        for (const bool named : {true, false}) {
            auto* cb = command(queue);
            if (!named)
                [cb useResidencySet:residencySet(@[image])];
            auto encoder = [cb computeCommandEncoder];
            if (named)
                [encoder useResource:image usage:MTLResourceUsageRead];
            dispatch(encoder, kernel());
            [encoder endEncoding];
            auto task = [cb openTask];
            commit(cb);
            check(imagesOf(task->batch.dispatches.at(0)) == ::named(@[image, view]), "target: a kernel finds it and its view");
            finish(cb);
        }
    }
}

// The statistics count the handles a dispatch does not find in the table it ends up with.
void statistics()
{
    @autoreleasepool {
        auto* queue = [device newCommandQueue];
        auto *found = texture(), *missing = texture();
        auto* bytes = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
        const uint64_t ids[]{[found argumentID], [missing argumentID]};
        std::memcpy(bytes.contents, ids, sizeof(ids));
        // The last slot of a large table, at the last index a kernel has.
        constexpr uint32_t end = 4 << 20;
        auto* large = [device newBufferWithLength:end options:MTLResourceStorageModeShared];
        std::memcpy((std::byte*)large.contents + end - 8, ids + 1, 8);
        handles.places = {{0, 0}, {0, 8}, {30, end - 8}};
        auto* cb = command(queue);
        [cb useResidencySet:residencySet(@[found])];
        const uint64_t unreachable = gDirectReach.unreachableKernel, implied = gDirectReach.impliedSet;
        for (unsigned e = 0; e < 3; ++e) {
            auto encoder = [cb computeCommandEncoder];
            [encoder setBuffer:bytes offset:0 atIndex:0];
            [encoder setBuffer:large offset:0 atIndex:30];
            for (unsigned i = 0; i < 4; ++i)
                dispatch(encoder, kernel());
            [encoder endEncoding];
        }
        commit(cb);
        handles.places.clear();
        same(gDirectReach.unreachableKernel - unreachable, 24, "statistics: two unreachable handles for each dispatch");
        same(gDirectReach.impliedSet - implied, 3, "statistics: a texture of a set, once for each encoder");
        finish(cb);
    }
}
} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        device = native_bridge_metal_open_direct(1, 7);
        auto& state = *gDirectDeviceState;
        state.backend->compute.reset(new native::Engine(mach_port_t(0), native::IovaWindow{}));
        const auto count = [](Class type, SEL name, std::atomic<uint64_t>& counter) {
            Method method = class_getInstanceMethod(type, name);
            const IMP old = method_getImplementation(method);
            if (name == @selector(directRange))
                method_setImplementation(method, imp_implementationWithBlock(^DirectRange(id object) {
                    ++counter;
                    return reinterpret_cast<DirectRange (*)(id, SEL)>(old)(object, name);
                }));
            else
                method_setImplementation(method, imp_implementationWithBlock(^id(id object) {
                    ++counter;
                    return reinterpret_cast<id (*)(id, SEL)>(old)(object, name);
                }));
        };
        count(NAMDirectTexture.class, @selector(directRange), rangesAsked);
        count(NAMDirectSampler.class, @selector(descriptor), samplersRead);
        const std::map<std::string, std::function<void()>> cases{
            {"changes", changes}, {"equal", equal}, {"lifetime", lifetime}, {"repeated", repeated},
            {"replay", replay}, {"samplers", samplers}, {"staged", staged}, {"statistics", statistics}, {"target", target}};
        std::set<std::string> chosen(argv + 1, argv + argc);
        for (const auto& [name, run] : cases)
            if (chosen.empty() || chosen.contains(name)) {
                std::printf("case %s\n", name.c_str());
                std::fflush(stdout);
                run();
            }
        std::printf("slim-reach: %u checks, %u failed\n", checks, failures);
        std::fflush(stdout);
        std::_Exit(failures != 0);
    }
}
