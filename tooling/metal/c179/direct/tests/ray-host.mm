// SPDX-License-Identifier: MIT
#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include "rt/bvh.hpp"
#include "rt/gpu_bvh.hpp"
#include "plans.inc"
#include "ray-kernels.inc"
#include "NativeAdrenoDirectShared.h"
#include "MappedCopy.hpp"
#include "ray-readback.mm"

namespace native = piano::a830;
static bool fuse = true, retire = true;
static unsigned submitted, retired;
namespace piano::a830 {
namespace detail {
struct Slice { std::shared_ptr<std::vector<std::byte>> data; size_t start, bytes; uint64_t base; };
struct EngineState {
    static size_t childBytes(const rt::AccelerationStructure& as) { return as.blas_heap_.size(); }
};
struct Completion { Engine::Batch work; };
struct Program { rt::GpuBvhKernel kernel; };
}
Engine::Engine(Backend) {}
Engine::~Engine() = default;
bool Engine::lost() const { return false; }
bool Engine::supports_raytracing() const { return fuse; }
Buffer::Buffer(std::shared_ptr<detail::Slice> s) : slice_(s) {}
size_t Buffer::size() const { return slice_ ? slice_->bytes : 0; }
uint64_t Buffer::gpu_address() const { return slice_->base + slice_->start; }
std::span<std::byte> Buffer::contents() const { return std::span(*slice_->data).subspan(slice_->start,size()); }
Buffer Engine::allocate(size_t bytes)
{
    static uint64_t address = 0x100000000;
    address += 0x2000000;
    return Buffer(std::make_shared<detail::Slice>(std::make_shared<std::vector<std::byte>>(bytes),0,bytes,address));
}
Heap Engine::allocate_heap(size_t bytes) { return Heap(allocate(bytes)); }
Buffer Heap::new_buffer(size_t start, size_t bytes) const
{
    check(start <= size() && bytes <= size()-start, "heap span");
    auto slice = std::make_shared<detail::Slice>(*backing_.slice_);
    slice->start = start;
    slice->bytes = bytes;
    return Buffer(slice);
}
Pipeline::Pipeline(std::shared_ptr<detail::Program> p) : program_(p) {}
Pipeline Engine::compile_air(std::span<const std::byte>, std::string_view name, Size threads, std::vector<uint32_t>*)
{
    using K = rt::GpuBvhKernel;
    check(threads[0] == 64, "group width");
    for (unsigned i=0; i<unsigned(K::count); ++i)
        if (rt::gpu_bvh_entry(K(i)) == name)
            return Pipeline(std::make_shared<detail::Program>(K(i)));
    throw std::runtime_error("unknown kernel");
}
Fence::Fence(std::shared_ptr<detail::Completion> c) : completion_(c) {}
Fence Engine::submit(const Batch& batch)
{
    ++submitted;
    return Fence(std::make_shared<detail::Completion>(batch));
}
bool Engine::wait(const Fence& fence)
{
    if (!retire)
        return false;
    for (const auto& d : fence.completion_->work.dispatches) {
        if (!d.pipeline) { // bridge read, all referenced heaps must still be present
            for (auto& b : d.bindings)
                if (b.acceleration_structure)
                    check(detail::EngineState::childBytes(*b.acceleration_structure) != 0, "TLAS lost child heap");
            continue;
        }
        std::array<uint32_t*,rt::bvh_slot_count> args{};
        for (const auto& b : d.bindings)
            args.at(b.index) = reinterpret_cast<uint32_t*>(b.buffer.contents().subspan(b.offset,b.length).data());
        auto [s,o,in,aux,params,ids] = args;
        auto* p = reinterpret_cast<const rt::GpuBvhParameters*>(params);
        using K = rt::GpuBvhKernel;
        unsigned groups = d.groups[0];
        if (d.indirect)
            std::memcpy(&groups,d.indirect->contents().data()+d.indirect_offset,4);
        for (unsigned i=0; i<64*groups; ++i) {
            switch (d.pipeline.program_->kernel) {
            case K::encode_geometry: cpu::bvh_encode_geometry(s,o,in,aux,p,i); break;
            case K::instance_bounds: cpu::bvh_instance_bounds(s,o,in,aux,p,ids,i); break;
            case K::encode_instances: cpu::bvh_encode_instances(s,o,p,i); break;
            case K::header: cpu::bvh_header(s,o,p,i); break;
            case K::copy_grid: cpu::bvh_copy_grid(s,in,p,i); break;
            case K::copy: cpu::bvh_copy(o,in,p,i); break;
            default: throw std::runtime_error("unexpected multi-leaf pass");
            }
        }
    }
    ++retired;
    return true;
}
}
static native::Engine engine(native::Backend::mock);
static native::rt::GpuBvhBuilder builder(engine, {});
struct Wait {
    bool wait(auto&, const native::Fence& fence) { return engine.wait(fence); }
};
namespace piano::direct {
enum class FailureReason { creation_accel_struct_refused, command_buffer_failed };
static void record_failure(FailureReason, const char*) {}
}

namespace render {
struct View { native::Buffer buffer; size_t offset = 0, length = 0; };
struct Blit { View source, destination; uint32_t bytes; };
struct Renderer {
    native::Buffer allocate(size_t bytes) { return engine.allocate(bytes); }
    void blit(const Blit& op, const char*)
    {
        check(op.bytes <= op.destination.length, "blit exceeds size destination");
        std::memcpy(op.destination.buffer.contents().data()+op.destination.offset,
                    op.source.buffer.contents().data(),op.bytes);
    }
};
static Renderer& unwrap(Renderer* r) { return *r; }
}
struct DirectRange {
    uint64_t gpu, host, offset, length;
    DirectRange region(uint64_t pos, uint64_t bytes) const { return {gpu,host,pos,bytes}; }
};
@interface NAMDirectResource : NSObject
@property(nonatomic,strong) id<MTLDevice> device;
@end
@implementation NAMDirectResource
@end
@interface NAMDirectBuffer : NAMDirectResource {
@public
    native::Buffer storage;
}
@end
@implementation NAMDirectBuffer
- (void*)contents { return storage.contents().data(); }
- (NSUInteger)length { return storage.size(); }
- (native::Buffer)computeBinding { return storage; }
- (DirectRange)directRange { return {storage.gpu_address(),0,0,storage.size()}; }
- (render::View)viewAt:(NSUInteger)offset length:(NSUInteger)length
{
    if (offset >= storage.size() || length > storage.size()-offset)
        throw std::out_of_range("view exceeds Metal resource");
    return {storage,offset,length ?: storage.size()-offset};
}
@end

@interface HostDevice : NSObject
@end
static id<MTLDevice> device;
static NAMDirectBuffer* buffer(size_t length, const void* source = nullptr)
{
    auto* result = [NAMDirectBuffer new];
    result.device = device;
    result->storage = engine.allocate(length);
    if (source)
        std::memcpy(result.contents,source,length);
    return result;
}

static void rejects(auto&& fn)
{
    try { fn(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error("invalid operation succeeded");
}
#ifdef TEST_NAM
static render::Renderer renderer;
struct Backend { native::Engine* compute = &engine; render::Renderer* render = &renderer; };
struct State { id<MTLDevice> device; Backend* backend; Wait bvh; };
static State* gDirectDeviceState;
static void directLoseDevice() { throw std::runtime_error("device lost"); }
static bool requested;
#define native_adreno_direct_rt_requested() requested
#include "ray.inc"
#undef native_adreno_direct_rt_requested

@interface HostCommand : NSObject {
@public
    std::vector<DirectSceneRef> scenes;
    std::vector<dispatch_block_t> tasks;
    std::vector<void (^)(id<MTLCommandBuffer>)> completions;
}
@property(nonatomic) MTLCommandBufferStatus status;
@property(nonatomic,strong) NSError* error;
@end
@implementation HostCommand
- (void)retainScene:(DirectSceneRef)scene { scenes.push_back(scene); }
- (void)holdReference:(id)object { (void)object; }
- (void)trackRange:(DirectRange)range write:(bool)write { (void)range; (void)write; }
- (void)endAccelerationEncoder:(dispatch_block_t)block { tasks.push_back([block copy]); }
- (void)addCompletedHandler:(void (^)(id<MTLCommandBuffer>))block { completions.push_back([block copy]); }
- (void)commit { self.status = MTLCommandBufferStatusCommitted; }
- (void)waitUntilCompleted
{
    for (auto block : tasks)
        block();
    self.status = MTLCommandBufferStatusCompleted;
    for (auto complete : completions)
        complete((id)self);
}
@end
@interface NAMDirectEncoder : NSObject
@property(nonatomic,strong) HostCommand* commandBuffer;
@property(nonatomic) BOOL ended;
@end
@implementation NAMDirectEncoder
- (void)fail:(NSString*)error { throw std::invalid_argument(error.UTF8String); }
- (BOOL)finish { self.ended = YES; return YES; }
- (void)recordUpdateFence:(id)fence { (void)fence; }
- (void)recordWaitForFence:(id)fence { (void)fence; }
@end
#include "DirectRayEncoder.inc"

// Read the generated single-leaf images. For the fixture's axis-aligned
// right triangle, barycentrics are the ray's x and y in object space.
static void traceCPU(const native::Binding& binding, bool top, const DirectSceneRef& scene,
                     const Ray* rays, Hit* hits)
{
    check(binding.index == 7 && binding.acceleration_structure == scene->structure && scene->top == top, "AS slot");
    auto words = [](const auto& ref) { return reinterpret_cast<const uint32_t*>(ref->placement->buffer.contents().data()); };
    auto leaf = [&](const auto& ref) {
        const auto* w = words(ref);
        auto base = ref->structure->gpu_resource_id();
        check(cpu::valid_image(w,base,ref->placement->buffer.size()), "invalid BVH image");
        return w + (cpu::load_address(w,6)-base)/4;
    };
    auto blas = top ? scene->children.at(0) : scene;
    const auto* tri = leaf(blas);
    const auto* inst = top ? leaf(scene) : nullptr;
    if (top)
        check(cpu::load_address(words(scene),32) == cpu::load_address(words(blas),6), "wrong child address");
    float v[9];
    std::memcpy(v,tri+1,sizeof v);
    for (unsigned i=0; i<64; ++i) {
        const auto& r = rays[i];
        const float t = (v[2]-r.z)/r.dz;
        const float u = (r.x-v[0])/(v[3]-v[0]), b = (r.y-v[1])/(v[7]-v[1]);
        const bool hit = t >= r.near && t <= r.far && u >= 0 && b >= 0 && u+b <= 1 &&
                         (!top || (r.mask & (inst[7] >> 8)));
        hits[i] = {t,u,b,unsigned(hit),tri[0],top ? inst[0] : 0,top ? words(scene)[34] : 0,{}};
    }
}

@interface Trace : NAMDirectEncoder
@end
@implementation Trace {
    struct Slot { DirectSceneRef scene; };
    std::array<Slot,31> _buffers;
    id<MTLBuffer> _input, _output;
    bool _top;
}
#include "binding.inc"
- (void)setComputePipelineState:(id)name { _top = [name isEqual:@"trace_instanced"]; }
- (void)setBuffer:(id<MTLBuffer>)value offset:(NSUInteger)offset atIndex:(NSUInteger)i
{
    check(!offset && i < 2, "ray buffer slot");
    if (i) _output = value;
    else _input = value;
}
- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)group
{
    check(grid.width == 1 && group.width == 64, "ray grid");
    native::Engine::Batch::Dispatch dispatch;
    for (unsigned i=0; i<_buffers.size(); ++i) {
        auto& slot = _buffers[i];
#include "consume.inc"
    }
    auto input = _input, output = _output;
    const auto top = _top;
    const auto scenes = self.commandBuffer->scenes;
    self.commandBuffer->tasks.push_back([^{
        {
#include "ready.inc"
        }
        traceCPU(dispatch.bindings.at(0),top,scenes.back(),(const Ray*)input.contents,(Hit*)output.contents);
    } copy]);
}
- (void)endEncoding { [self finish]; }
@end
@implementation HostCommand (Encoders)
- (id)accelerationStructureCommandEncoder
{
    auto* enc = [NAMDirectAccelerationEncoder new];
    enc.commandBuffer = self;
    return enc;
}
- (id)computeCommandEncoder
{
    auto* enc = [Trace new];
    enc.commandBuffer = self;
    return enc;
}
@end

@implementation HostDevice
#include "answers.inc"
- (NSString*)name { return @"CPU fixture"; }
- (id)device { return self; }
- (id)newCommandQueue { return self; }
- (id)commandBuffer { return [HostCommand new]; }
- (id)newFunctionWithName:(NSString*)name { return name; }
- (id)newComputePipelineStateWithFunction:(id)fn error:(NSError**)error { (void)error; return fn; }
- (id)newBufferWithLength:(NSUInteger)n options:(NSUInteger)opts { (void)opts; return buffer(n); }
- (id)newBufferWithBytes:(const void*)src length:(NSUInteger)n options:(NSUInteger)opts
{ (void)opts; return buffer(n,src); }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor*)desc
{
    auto* object = [NAMDirectAccelerationStructure new];
    object.device = device;
    object.size = [self accelerationStructureSizesWithDescriptor:desc].accelerationStructureSize;
    object.placement = allocateDirectAS(object.size);
    return object;
}
@end
int runTests()
{
    @autoreleasepool {
        Backend backend;
        device = (id)[HostDevice new];
        State state{device,&backend,{}};
        gDirectDeviceState = &state;
        for (bool req : {true,false})
            for (bool supported : {true,false}) {
                requested = req;
                fuse = supported;
                check(device.supportsRaytracing == (req && supported) && !device.supportsRaytracingFromRender, "RT truth table");
            }
        requested = fuse = true;
        rayReadback(device,(id)device);
        check(submitted == 6 && retired == 6, "build retirement");
        puts("PASS NAM CPU 4 capability combinations, 384 rays, 6 build fences, 3 completions");

        auto* cmd = [HostCommand new];
        auto* encoder = (NAMDirectAccelerationEncoder*)[cmd accelerationStructureCommandEncoder];
        auto mesh = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        auto* src = (NAMDirectAccelerationStructure*)[device newAccelerationStructureWithDescriptor:mesh];
        auto* dst = (NAMDirectAccelerationStructure*)[device newAccelerationStructureWithDescriptor:mesh];
        id<MTLBuffer> sizes = (id)buffer(24);
        memset(sizes.contents,0xaa,sizes.length);
        id<MTLBuffer> scratch = (id)buffer(257);
        [encoder buildAccelerationStructure:src descriptor:mesh scratchBuffer:scratch scratchBufferOffset:0];
        [encoder copyAndCompactAccelerationStructure:src toAccelerationStructure:dst];
        [encoder writeCompactedAccelerationStructureSize:dst toBuffer:sizes offset:4];
        [encoder writeCompactedAccelerationStructureSize:dst toBuffer:sizes offset:12 sizeDataType:MTLDataTypeULong];
        rejects([&]{ [encoder writeCompactedAccelerationStructureSize:dst toBuffer:sizes offset:21]; });
        rejects([&]{ [encoder copyAccelerationStructure:src toAccelerationStructure:src]; });
        auto* foreign = buffer(256);
        foreign.device = nil;
        rejects([&]{ [encoder buildAccelerationStructure:src descriptor:mesh
                                          scratchBuffer:(id)foreign scratchBufferOffset:0]; });
        [encoder endEncoding];
        rejects([&]{ dst.scene->checkReady(); });
        [cmd commit];
        [cmd waitUntilCompleted];
        dst.scene->checkReady();
        auto* values = static_cast<uint32_t*>(sizes.contents);
        check(values[0] == 0xaaaaaaaa && values[1] == 256 && values[2] == 0xaaaaaaaa &&
              values[3] == 256 && values[4] == 0 && values[5] == 0xaaaaaaaa, "size spans");
        check(submitted == 8 && retired == 8, "copy fence");
        puts("PASS NAM CPU empty build, compact copy, 32/64-bit size guards, foreign and pending");
    }
    return 0;
}
#endif

#ifdef TEST_BRIDGE
namespace direct = native;
namespace piano::a830 {
struct NBDirectComputeEngine {
    Heap new_heap(size_t n) { return engine.allocate_heap(n); }
    Buffer new_buffer(size_t n) { return engine.allocate(n); }
    Fence submit(const Engine::Batch& batch) { return engine.submit(batch); }
};
}
static native::NBDirectComputeEngine* directEngine()
{
    static native::NBDirectComputeEngine instance;
    return &instance;
}
struct NmbEncoder { std::vector<std::function<bool()>> tasks; };
static int enqueueDirect(NmbEncoder* e, std::function<bool()> fn)
{
    e->tasks.push_back(std::move(fn));
    return 1;
}
static struct { Wait buildFence, copyFence, computeFence; } gDirectState;
@class NBTexture, NBSampler, NBComputePipeline;
@compatibility_alias NBBuffer NAMDirectBuffer;
@compatibility_alias NBObject NSObject;
static native::Buffer directBuffer(NBBuffer* b) { return b ? b->storage : native::Buffer{}; }
@interface NBEncoder : NSObject
@property(nonatomic) NmbEncoder* handle;
@end
@implementation NBEncoder
- (NBEncoder*)commandBuffer { return self; }
- (void)refuse:(NSString*)s { throw std::invalid_argument(s.UTF8String); }
@end
#define ENCODE(...) do { __VA_ARGS__; } while (0)
static void sys_dcache_flush(void*, size_t) {}
#include "DirectRayBatch.inc"
#include "batch.inc"
#include "bridge.inc"
static bool directRayTracing() { return fuse; }
static int nmb_encoder_set_buffer(NmbEncoder*, int, void*, int, uint32_t) { return 1; }
@interface BridgeCompute : NBEncoder {
@public
    DirectEncoder work;
}
@end
@implementation BridgeCompute
- (DirectEncoder*)nativeCompute { return &work; }
- (void)check:(int)ok what:(const char*)name { if (!ok) throw std::runtime_error(name); }
#include "setter.inc"
@end

static native::Engine::Batch::Dispatch bindTrace(const DirectEncoder& encoder)
{
    native::Engine::Batch::Dispatch work;
    for (unsigned index = 0; index < encoder.buffers.size(); ++index) {
        const auto& slot = encoder.buffers[index];
#include "bridge-consume.inc"
    }
    return work;
}

static NBAccelerationStructure* allocate(size_t bytes)
{
    auto* object = [NBAccelerationStructure new];
    object.size = bytes;
    object.placement = allocateDirectAS(bytes);
    return object;
}

int runTests()
{
    @autoreleasepool {
        const float data[] = {0,0,0,1,0,0,0,1,0};
        auto tri = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        tri.vertexBuffer = (id)buffer(sizeof data, data);
        tri.vertexStride = 12;
        tri.triangleCount = 1;
        auto mesh = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        mesh.geometryDescriptors = @[tri];
        auto* blas = allocate(256);
        auto* tlas = allocate(16*1024*1024);
        auto* copy = allocate(512);
        auto* build = [NBAccelerationEncoder new];
        NmbEncoder builds, traces;
        build.handle = &builds;
        id<MTLBuffer> scratch = (id)buffer(513);
        auto record = [&] {
            [build buildAccelerationStructure:(id)blas descriptor:mesh scratchBuffer:scratch scratchBufferOffset:256];
        };
        rejects([&]{ [build buildAccelerationStructure:(id)allocate(255) descriptor:mesh
                                            scratchBuffer:scratch scratchBufferOffset:0]; });
        rejects([&]{ [build buildAccelerationStructure:(id)blas descriptor:mesh
                                            scratchBuffer:scratch scratchBufferOffset:260]; });
        rejects([&]{ [build buildAccelerationStructure:(id)blas descriptor:mesh
                                            scratchBuffer:scratch scratchBufferOffset:NSUIntegerMax]; });
        check(builds.tasks.empty(), "invalid views reached queue");
        record();
        MTLAccelerationStructureInstanceDescriptor instance{};
        for (int i=0; i<3; ++i)
            instance.transformationMatrix.columns[i].elements[i] = 1;
        instance.mask = 255;
        auto scene = [MTLInstanceAccelerationStructureDescriptor descriptor];
        scene.instanceCount = 1;
        scene.instanceDescriptorBuffer = (id)buffer(sizeof instance,&instance);
        scene.instancedAccelerationStructures = @[(id)blas];
        [build buildAccelerationStructure:(id)tlas descriptor:scene scratchBuffer:scratch scratchBufferOffset:0];
        [build copyAccelerationStructure:(id)tlas toAccelerationStructure:(id)copy];
        auto* encoder = [BridgeCompute new];
        encoder.handle = &traces;
        auto& work = encoder->work;
        rejects([&]{ [encoder setAccelerationStructure:(id)scratch atBufferIndex:7]; });
        rejects([&]{ [encoder setAccelerationStructure:(id)tlas atBufferIndex:native::buffer_slots]; });
        auto append = [&](NBAccelerationStructure* as) {
            [encoder setAccelerationStructure:(id)as atBufferIndex:7];
            auto d = bindTrace(work);
            check(d.bindings.size() == 1 && d.bindings[0].index == 7, "bridge AS binding");
            check(work.append(&traces,std::move(d)) == 1, "queue trace");
        };
        append(tlas);
        append(copy);
        [encoder setAccelerationStructure:nil atBufferIndex:7];
        check(bindTrace(work).bindings.empty(), "bridge clear");
        work.batch.reset();
        check(traces.tasks.size() == 1, "merged trace batch");
        rejects([&]{ traces.tasks[0](); });
        check(!submitted, "pending trace reached submit");
        check(builds.tasks[0]() && builds.tasks[1](), "BLAS/TLAS");
        rejects([&]{ traces.tasks[0](); });
        check(submitted == 2 && builds.tasks[2]() && traces.tasks[0](), "copy + trace retirement");
        check(copy.nativeView.structure->compacted_size() == 384, "TLAS copy size");
        record();
        auto pending = blas.nativeView.structure;
        rejects([&]{ pending->checkReady(); });
        check(builds.tasks[3](), "rebuild");
        rejects([&]{ traces.tasks[0](); });
        [build refitAccelerationStructure:(id)tlas descriptor:scene destination:nil
                           scratchBuffer:scratch scratchBufferOffset:0];
        check(builds.tasks[4](), "TLAS refit");
        append(tlas);
        check(traces.tasks[1](), "refreshed trace");
        auto* other = allocate(256);
        [build refitAccelerationStructure:(id)blas descriptor:mesh destination:(id)other
                           scratchBuffer:scratch scratchBufferOffset:0];
        check(builds.tasks[5]() && other.nativeView.structure->compacted_size() == 256, "out of place refit");
        pending->checkReady();
        record();
        retire = false;
        rejects([&]{ builds.tasks[6](); });
        rejects([&]{ blas.nativeView.structure->checkReady(); });
        rejects([&]{ traces.tasks[1](); });
        check(submitted == retired+1, "pending fence");
        retire = true;
        tri.vertexBuffer = (id)buffer(32);
        record();
        rejects([&]{ builds.tasks[7](); });
        check(submitted == retired+1, "bad vertex span submitted");
        tri.vertexBuffer = (id)buffer(sizeof data, data);
        const uint32_t indices[] = {0,1,3};
        tri.indexType = MTLIndexTypeUInt32;
        tri.indexBuffer = (id)buffer(sizeof indices, indices);
        record();
        const auto beforeInvalid = retired;
        rejects([&]{ builds.tasks[8](); });
        check(retired == beforeInvalid+1, "bad index should be detected by the kernel");
        rejects([&]{ blas.nativeView.structure->checkReady(); });
        tri.indexBuffer = nil;
        std::weak_ptr<DirectASPlacement> owner;
        NmbEncoder parked;
        @autoreleasepool {
            auto* object = allocate(256);
            owner = object.placement;
            build.handle = &parked;
            tri.vertexBuffer = (id)buffer(sizeof data, data);
            [build buildAccelerationStructure:(id)object descriptor:mesh scratchBuffer:scratch scratchBufferOffset:0];
        }
        check(!owner.expired() && parked.tasks[0](), "early placement release");
        parked.tasks.clear();
        check(owner.expired(), "placement retained after command release");
        DirectEncoder plain;
        native::Engine::Batch::Dispatch ordinary;
        check(plain.append(&parked,std::move(ordinary)) == 1 && parked.tasks[0](), "ordinary dispatch");
        printf("PASS bridge CPU pending/build/copy/rebuild/refit/stale/failed, submitted=%u retired=%u\n",
               submitted,retired);
    }
    return 0;
}
#endif

int main()
{
    try { return runTests(); }
    catch (const std::exception& e) { std::fprintf(stderr,"FAIL %s\n",e.what()); return 1; }
}
