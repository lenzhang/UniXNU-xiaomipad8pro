/* SPDX-License-Identifier: MIT */
// What a render encoder's stream carries from its calls to the worker. The frontend is the real one: its encoder records and
// its task replays. The backend is replaced by one that notes the state each draw finds, buffers by allocation and offset,
// and counts the calls it gets. Every scene goes to the encoder and, beside it, to a plain model of Metal's state. The draws
// must agree, and the backend must get one call per actual change between two draws and no more.
#import <Foundation/Foundation.h>
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"
#include <functional>
#include <map>
#include <string>

// ---- the backend

namespace piano::a830::render::detail {
struct Allocation {
    int id;
    std::vector<std::byte> bytes;
};
struct Device {
    static RenderBuffer make(std::shared_ptr<Allocation> allocation, uint64_t offset, uint64_t length)
    {
        RenderBuffer buffer(std::move(allocation));
        buffer.offset_ = offset;
        buffer.length_ = length;
        return buffer;
    }
    static const std::shared_ptr<Allocation>& allocation(const RenderBuffer& buffer) { return buffer.allocation_; }
    static uint64_t offset(const RenderBuffer& buffer) { return buffer.offset_; }
    static uint64_t length(const RenderBuffer& buffer) { return buffer.length_; }
};
} // namespace piano::a830::render::detail
using Fake = render::detail::Device;
struct piano_render_buffer { render::RenderBuffer value; };
struct piano_render_pipeline { int id; };
struct piano_render_commands {};

uint64_t render::RenderBuffer::size() const noexcept { return length_; }
uint64_t render::RenderBuffer::gpu_address() const noexcept { return uint64_t(allocation_->id) << 32 | offset_; }
std::span<std::byte> render::RenderBuffer::contents() const noexcept
{ return std::span(allocation_->bytes).subspan(offset_, length_); }
render::RenderBuffer render::RenderBuffer::suballocate(uint64_t offset, uint64_t length, std::shared_ptr<const void> lease) const
{
    auto part = *this;
    part.offset_ += offset;
    part.length_ = length;
    part.lease_ = std::move(lease);
    return part;
}
render::RenderBuffer render::unwrap(const piano_render_buffer* buffer) { return buffer->value; }
piano_render_buffer* render::wrap(RenderBuffer buffer) { return new piano_render_buffer{std::move(buffer)}; }

bool native::vfd::valid_gpu_range(uint64_t iova, uint64_t size, uint32_t alignment) noexcept
{ return iova && size && !(iova % alignment); }

// The state a draw finds, for the backend and for the model.
struct State {
    struct Buffer {
        int id = 0;
        uint64_t offset = 0;
        uint32_t stride = PIANO_RENDER_VERTEX_STRIDE_DYNAMIC;
        bool operator==(const Buffer&) const = default;
    };
    struct Texture {
        int id = 0;
        bool writable = false;
        bool operator==(const Texture&) const = default;
    };
    struct Sampler {
        int id = 0;   // its anisotropy
        float min = 0, max = 0;
        bool operator==(const Sampler&) const = default;
    };
    int pipeline = 0;
    std::array<std::array<Buffer, 31>, 2> buffers;
    std::array<std::array<Texture, 31>, 2> textures;
    std::array<std::array<Sampler, 16>, 2> samplers;
    std::array<double, 6> viewport{};
    std::array<int, 4> scissor{};
    std::array<float, 4> blend{};
    std::array<int, 2> stencil{};
    std::array<uint8_t, 16> depth{0, 7};
    std::array<float, 7> rasterizer{};
    std::array<uint32_t, 2> amplification{};
    uint64_t visibility = 0;   // mode, then offset

    // The calls it takes to get here from `before`.
    unsigned changes(const State& before) const
    {
        unsigned n = (pipeline != before.pipeline) + (viewport != before.viewport) + (scissor != before.scissor) +
                     (blend != before.blend) + (stencil != before.stencil) + (depth != before.depth) + (rasterizer != before.rasterizer);
        for (unsigned stage = 0; stage < 2; ++stage) {
            for (unsigned i = 0; i < 31; ++i)
                n += (buffers[stage][i] != before.buffers[stage][i]) + (textures[stage][i] != before.textures[stage][i]);
            for (unsigned i = 0; i < 16; ++i)
                n += samplers[stage][i] != before.samplers[stage][i];
        }
        return n;
    }
    std::string text() const
    {
        std::string out = "p" + std::to_string(pipeline);
        const auto add = [&]<class... Values>(const char* format, Values... values) {
            char line[200];
            std::snprintf(line, sizeof(line), format, values...);
            out += line;
        };
        for (unsigned stage = 0; stage < 2; ++stage) {
            for (unsigned i = 0; i < 31; ++i) {
                if (const auto& b = buffers[stage][i]; b != Buffer{})
                    add(" %cb%u=%d+%llu/%d", "vf"[stage], i, b.id, (unsigned long long)b.offset, int(b.stride));
                if (const auto& t = textures[stage][i]; t != Texture{})
                    add(" %ct%u=%d%s", "vf"[stage], i, t.id, t.writable ? "w" : "");
            }
            for (unsigned i = 0; i < 16; ++i)
                if (const auto& s = samplers[stage][i]; s != Sampler{})
                    add(" %cs%u=%d,%g,%g", "vf"[stage], i, s.id, s.min, s.max);
        }
        out += " view";
        for (double v : viewport) add(",%g", v);
        out += " cut";
        for (int v : scissor) add(",%d", v);
        out += " blend";
        for (float v : blend) add(",%g", v);
        add(" ref%d,%d ds", stencil[0], stencil[1]);
        for (uint8_t v : depth) add("%x", v);
        out += " ras";
        for (float v : rasterizer) add(",%g", v);
        add(" amp%u,%u vis%llx", amplification[0], amplification[1], (unsigned long long)visibility);
        return out;
    }
};

static int idOf(const render::RenderBuffer& buffer) { return Fake::allocation(buffer)->id; }

struct Pass {
    State state;
    uint32_t barrier = 0;
    std::vector<std::string> draws;   // with their state, the barrier before them and the first word of vertex buffer 0
    std::vector<uint64_t> queries;
    unsigned states = 0, handed = 0, barriers = 0;   // backend calls: for state, for draws, for barriers
    bool ended = false;
};
struct piano_render_encoder { Pass pass; };
static Pass replayed;
static std::vector<piano_render_viewport_scissor> otherViewports;   // the last call's
static std::map<int, std::weak_ptr<render::detail::Allocation>>& allocations()
{
    [[clang::no_destroy]] static std::map<int, std::weak_ptr<render::detail::Allocation>> all;
    return all;
}
static uint32_t firstWord(const State& state)
{
    const auto& bound = state.buffers[0][0];
    const auto allocation = allocations()[bound.id].lock();
    uint32_t word = 0;
    if (allocation && bound.offset + 4 <= allocation->bytes.size())
        std::memcpy(&word, allocation->bytes.data() + bound.offset, 4);
    return word;
}
static void drawn(Pass& pass, const std::string& what)
{
    pass.draws.push_back(what + " after" + std::to_string(std::exchange(pass.barrier, 0)) + " word" +
                         std::to_string(firstWord(pass.state)) + " " + pass.state.text());
}
static std::string viewText(int id, uint64_t offset, uint64_t length)
{ return std::to_string(id) + "+" + std::to_string(offset) + ":" + std::to_string(length); }
static std::string viewText(const piano_render_view& view)
{ return view.buffer ? viewText(idOf(view.buffer->value), view.offset, view.length) : "none"; }

static thread_local std::string lastError;
static int refuse(const char* why) { lastError = why; return PIANO_RENDER_OK + 1; }
extern "C" {
const char* piano_render_last_error(void) { return lastError.c_str(); }
void piano_render_buffer_destroy(piano_render_buffer* buffer) { delete buffer; }
void piano_render_pipeline_destroy(piano_render_pipeline*) {}
void piano_render_commands_destroy(piano_render_commands* commands) { delete commands; }
void piano_render_encoder_destroy(piano_render_encoder* encoder)
{
    replayed = std::move(encoder->pass);
    delete encoder;
}
int piano_render_buffer_allocate(piano_render_engine*, size_t bytes, piano_render_buffer** out)
{
    static int next = 1000;
    auto allocation = std::make_shared<render::detail::Allocation>(render::detail::Allocation{next++, std::vector<std::byte>(bytes)});
    allocations()[allocation->id] = allocation;
    *out = new piano_render_buffer{Fake::make(allocation, 0, bytes)};
    return PIANO_RENDER_OK;
}
void* piano_render_buffer_contents(piano_render_buffer* buffer) { return buffer->value.contents().data(); }
int piano_render_set_pipeline(piano_render_encoder* e, const piano_render_pipeline* pipeline)
{
    ++e->pass.states;
    e->pass.state.pipeline = pipeline->id;
    return PIANO_RENDER_OK;
}
static int bind(piano_render_encoder* e, uint32_t stage, uint32_t slot, const piano_render_view& view, uint32_t stride)
{
    ++e->pass.states;
    if (slot >= 31)
        return refuse("buffer slot");
    e->pass.state.buffers[stage][slot] = {0, 0, stride};
    if (view.buffer) {
        if (view.offset + view.length > view.buffer->value.size())
            return refuse("a bound view ends behind its buffer");
        e->pass.state.buffers[stage][slot] = {idOf(view.buffer->value), Fake::offset(view.buffer->value) + view.offset, stride};
    }
    return PIANO_RENDER_OK;
}
int piano_render_set_vertex_buffer(piano_render_encoder* e, uint32_t slot, piano_render_view view, uint32_t stride)
{ return bind(e, 0, slot, view, stride); }
int piano_render_set_buffer(piano_render_encoder* e, uint32_t stage, uint32_t slot, piano_render_view view)
{ return bind(e, stage, slot, view, PIANO_RENDER_VERTEX_STRIDE_DYNAMIC); }
int piano_render_set_texture(piano_render_encoder* e, uint32_t stage, uint32_t slot, const piano_render_texture_desc* desc)
{
    ++e->pass.states;
    if (slot >= 31)
        return refuse("texture slot");
    e->pass.state.textures[stage][slot] = desc ? State::Texture{idOf(desc->memory.buffer->value), desc->writable != 0} : State::Texture{};
    return PIANO_RENDER_OK;
}
int piano_render_set_sampler(piano_render_encoder* e, uint32_t stage, uint32_t slot, const piano_render_sampler_desc* desc)
{
    ++e->pass.states;
    if (slot >= 16)
        return refuse("sampler slot");
    e->pass.state.samplers[stage][slot] = desc ? State::Sampler{int(desc->max_anisotropy), desc->min_lod, desc->max_lod} : State::Sampler{};
    return PIANO_RENDER_OK;
}
int piano_render_set_viewport(piano_render_encoder* e, double x, double y, double w, double h, double n, double f)
{
    ++e->pass.states;
    e->pass.state.viewport = {x, y, w, h, n, f};
    return PIANO_RENDER_OK;
}
int piano_render_set_scissor(piano_render_encoder* e, int32_t x, int32_t y, int32_t w, int32_t h)
{
    ++e->pass.states;
    e->pass.state.scissor = {x, y, w, h};
    return PIANO_RENDER_OK;
}
int piano_render_set_other_viewports(piano_render_encoder* e, const piano_render_viewport_scissor* others, uint32_t count)
{
    ++e->pass.states;
    otherViewports.assign(others, others + count);
    return PIANO_RENDER_OK;
}
int piano_render_set_blend_color(piano_render_encoder* e, float r, float g, float b, float a)
{
    ++e->pass.states;
    e->pass.state.blend = {r, g, b, a};
    return PIANO_RENDER_OK;
}
int piano_render_set_stencil_reference(piano_render_encoder* e, uint8_t front, uint8_t back)
{
    ++e->pass.states;
    e->pass.state.stencil = {front, back};
    return PIANO_RENDER_OK;
}
int piano_render_set_depth_stencil(piano_render_encoder* e, const piano_render_depth_stencil* state)
{
    ++e->pass.states;
    std::memcpy(e->pass.state.depth.data(), state, sizeof(*state));
    return PIANO_RENDER_OK;
}
int piano_render_set_rasterizer(piano_render_encoder* e, const piano_render_rasterizer* r)
{
    ++e->pass.states;
    e->pass.state.rasterizer = {float(r->cull_mode), float(r->winding), float(r->triangle_fill_mode), float(r->depth_clip_mode),
                                r->depth_bias, r->slope_scale, r->clamp};
    return PIANO_RENDER_OK;
}
int piano_render_set_amplification(piano_render_encoder* e, uint32_t index, uint32_t layer)
{
    e->pass.state.amplification = {index, layer};
    return PIANO_RENDER_OK;
}
int piano_render_set_visibility_result_mode(piano_render_encoder* e, uint32_t mode, uint64_t offset)
{
    ++e->pass.states;
    e->pass.state.visibility = mode ? uint64_t(mode) << 32 | offset : 0;
    if (mode && !std::ranges::count(e->pass.queries, e->pass.state.visibility))   // the engine has one query per offset
        e->pass.queries.push_back(e->pass.state.visibility);
    return PIANO_RENDER_OK;
}
int piano_render_memory_barrier(piano_render_encoder* e, uint32_t scope, uint32_t after, uint32_t before)
{
    ++e->pass.barriers;
    e->pass.barrier |= scope | after << 8 | before << 16;
    return PIANO_RENDER_OK;
}
int piano_render_draw_patches(piano_render_encoder* e, const piano_render_patch_draw_desc* d)
{
    ++e->pass.handed;
    drawn(e->pass, "patches " + std::to_string(d->first_patch) + "+" + std::to_string(d->patch_count) + "x" + std::to_string(d->instances) +
          " factors " + viewText(d->factors) + "/" + std::to_string(d->factor_instance_stride) + "*" + std::to_string(int(d->factor_scale)));
    return PIANO_RENDER_OK;
}
int piano_render_writes(const piano_render_encoder*, piano_render_view, int* writes) { *writes = 0; return PIANO_RENDER_OK; }
void piano_render_set_metal_residency_stats(void (*)(uint64_t*, uint64_t*)) {}
int piano_render_can_stay_open(const piano_render_encoder*, int* open) { *open = 0; return PIANO_RENDER_OK; }
int piano_render_end(piano_render_engine*, const piano_render_encoder* e, piano_render_commands** out)
{
    if (std::exchange(lastError, {}) == "refuse the pass")
        return refuse("the pass was refused");
    const_cast<piano_render_encoder*>(e)->pass.ended = true;
    *out = new piano_render_commands;
    return PIANO_RENDER_OK;
}
}
int render::draw(piano_render_encoder* e, const piano_render_draw_desc* d, const BufferView* indices)
{
    ++e->pass.handed;
    const auto view = [](const BufferView& v) { return viewText(idOf(v.buffer), Fake::offset(v.buffer) + v.offset, v.length); };
    std::string what = "draw" + std::to_string(d->primitive) + " " + std::to_string(d->base_vertex) + "+" + std::to_string(d->count) +
        "x" + std::to_string(d->instances) + "@" + std::to_string(d->base_instance) + " r" + std::to_string(d->primitive_restart) +
        " l" + std::to_string(d->provoking_vertex_last);
    if (indices)
        what += " i" + std::to_string(d->index_type) + " " + view(*indices);
    if (d->indirect.buffer)
        what += " args " + viewText(d->indirect) + " of " + viewText(d->indices);
    drawn(e->pass, what);
    return PIANO_RENDER_OK;
}
int render::draw_indexed_batch(piano_render_encoder* e, std::span<const IndexedDraw> batch)
{
    if (batch.size() > 64)
        return refuse("more than 64 draws at once");
    for (const auto& one : batch) {
        const auto& c = one.command;
        const piano_render_draw_desc d{.primitive = uint32_t(c.primitive), .index_type = uint32_t(c.index_type), .count = c.vertex_count,
            .instances = c.instance_count, .base_vertex = c.base_vertex, .base_instance = c.base_instance,
            .primitive_restart = one.primitive_restart, .provoking_vertex_last = one.provoking_vertex_last};
        draw(e, &d, &one.indices);
    }
    e->pass.handed -= unsigned(batch.size()) - 1;
    return PIANO_RENDER_OK;
}
const render::RenderCommands& render::unwrap(const piano_render_commands*) { [[clang::no_destroy]] static RenderCommands none; return none; }
alignas(16) static std::byte engineStorage[sizeof(render::DirectRenderEngine)];
render::DirectRenderEngine& render::unwrap(piano_render_engine*) { return *reinterpret_cast<DirectRenderEngine*>(engineStorage); }
uint64_t render::DirectRenderEngine::submit_pipelined(const RenderCommands&) { return 1; }
void render::DirectRenderEngine::drain_if_written(const RenderBuffer&) {}
bool render::DirectRenderEngine::write_pending(const RenderBuffer&) const { return false; }
bool render::DirectRenderEngine::lost() const { return false; }
thread_local render::RenderResidencyScope* render::RenderResidencyScope::active_ = nullptr;
bool render::RuntimeTrace::any_heap_capturing() { return false; }

// ---- the front end's objects

static unsigned checks, failures;
static const char* scene = "";
static void check(bool ok, const char* what, long line)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s (line %ld): %s\n", scene, line, what);
    }
}
#define CHECK(x) check((x), #x, __LINE__)

static id<MTLDevice> gDevice;
@interface HostCommand : NAMDirectCommandBuffer {
@public
    void (^task)(void);
    std::string failure;   // the first one
}
@end
@implementation HostCommand
- (void)endRenderEncoder:(void (^)(void))body link:(const std::shared_ptr<DirectRenderLink>&)link { task = [body copy]; }
- (void)fail:(NSString*)reason accounting:(piano::direct::FailureReason)kind detail:(const char*)detail
{
    if (failure.empty())
        failure = detail ? detail : reason.UTF8String;
}
- (void)fail:(NSString*)reason { [self fail:reason accounting:{} detail:nullptr]; }
@end
@interface HostTexture : NAMDirectTexture {
@public
    bool shaderWrites;
}
@end
@implementation HostTexture
- (DirectRange)directRange { return directStorage(backing); }
- (bool)shaderStorageWritable { return shaderWrites; }
- (piano_render_texture_desc)sampledDescriptor
{
    if (!backing)
        throw std::invalid_argument("Direct sampled texture has no backing");
    return {{backing.get(), 0, 0}};
}
@end
// Its commands are calls the scene gives: what recordDraws: makes of its records is another file's.
@interface HostIndirect : NAMDirectIndirectCommandBuffer {
@public
    void (^commands)(id<MTLRenderCommandEncoder>);
}
@end
@implementation HostIndirect
- (BOOL)compute { return NO; }
- (NSUInteger)size { return 8; }
- (NAMDirectBuffer*)directCommandStorage { return nil; }
- (DirectRange)directRange { return {}; }
- (void)recordDraws:(NSRange)range into:(id<MTLRenderCommandEncoder>)encoder declared:(NSSet*)declared
           commands:(NAMDirectCommandBuffer*)owner { commands(encoder); }
@end

static NAMDirectBuffer* buffer(size_t length = 256)
{
    auto* made = [NAMDirectBuffer new];
    made.device = gDevice;
    made->_length = length;
    piano_render_buffer* raw = nullptr;
    piano_render_buffer_allocate(nullptr, length, &raw);
    made->backing = BufferHandle(raw, piano_render_buffer_destroy);
    return made;
}
static int idOf(NAMDirectBuffer* buffer) { return buffer ? idOf(buffer->backing->value) : 0; }
static uint64_t startOf(NAMDirectBuffer* buffer) { return buffer ? Fake::offset(buffer->backing->value) : 0; }
static HostTexture* texture(bool writes = false)
{
    auto* made = [HostTexture new];
    made.device = gDevice;
    made->shaderWrites = writes;
    made->layout = tex::TextureLayout::create({.format = tex::Format::bgra8_unorm, .width = 4, .height = 4});
    piano_render_buffer* raw = nullptr;
    piano_render_buffer_allocate(nullptr, 4096, &raw);
    made->backing = BufferHandle(raw, piano_render_buffer_destroy);
    return made;
}
static NAMDirectSampler* sampler(int anisotropy)
{
    auto* desc = [MTLSamplerDescriptor new];
    desc.maxAnisotropy = NSUInteger(anisotropy);
    desc.lodMaxClamp = 5;
    auto* made = [NAMDirectSampler new];
    made.device = gDevice;
    made.descriptor = desc;
    return made;
}
static NAMDirectRenderPipeline* pipeline(int id)
{
    auto* made = [NAMDirectRenderPipeline new];
    made.device = gDevice;
    made->pipeline = std::make_shared<piano_render_pipeline>(id);
    made->amplificationMax = 2;
    made->amplified[2] = made->amplified[1] = std::make_shared<piano_render_pipeline>(id + 100);
    made->vertexName = [NSString stringWithFormat:@"v%d", id];
    made->fragmentName = [NSString stringWithFormat:@"f%d", id];
    return made;
}
static NAMDirectDepthStencil* depth(MTLCompareFunction compare)
{
    auto* desc = [MTLDepthStencilDescriptor new];
    desc.depthCompareFunction = compare;
    desc.depthWriteEnabled = YES;
    auto* made = [NAMDirectDepthStencil new];
    made.device = gDevice;
    made->nativeState = directDepthStencilState(desc);
    return made;
}

// One render encoder with the model beside it.
struct Scene {
    HostCommand* commands = [HostCommand new];
    NAMDirectRenderEncoder* e = nil;
    State now, drawn;
    uint32_t barrier = 0;
    std::vector<std::string> expected;
    std::vector<uint64_t> queries;
    unsigned changes = 0;      // the least calls the draws' state takes
    uint64_t entries = 0;      // the stream's
    size_t bytes = 0;          // the arena's
    std::string thrown;        // by the task

    Scene() { [commands beginEncoder]; begin(); }
    void begin()
    {
        e = [NAMDirectRenderEncoder new];
        e.device = gDevice;
        e.commandBuffer = commands;
        e->_arena = [commands commandArena];
        bytes = e->_arena->stats().used;
        e->pass = std::shared_ptr<piano_render_encoder>(new piano_render_encoder, piano_render_encoder_destroy);
        [e recordArgumentResources];
        now = drawn = {};
        barrier = 0;
        expected.clear();
        queries.clear();
        changes = 0;
    }
    void use(NAMDirectRenderPipeline* p) { [e setRenderPipelineState:p]; now.pipeline = p->pipeline->id; }
    void vb(unsigned i, NAMDirectBuffer* b, NSUInteger offset = 0, NSUInteger stride = MTLAttributeStrideStatic)
    {
        if (stride == MTLAttributeStrideStatic)
            [e setVertexBuffer:b offset:offset atIndex:i];
        else
            [e setVertexBuffer:b offset:offset attributeStride:stride atIndex:i];
        now.buffers[0][i] = {idOf(b), b ? offset : 0, stride == MTLAttributeStrideStatic ? UINT32_MAX : uint32_t(stride)};
    }
    void fb(unsigned i, NAMDirectBuffer* b, NSUInteger offset = 0)
    {
        [e setFragmentBuffer:b offset:offset atIndex:i];
        now.buffers[1][i] = {idOf(b), b ? offset : 0};
    }
    void tex(unsigned stage, unsigned i, HostTexture* t)
    {
        if (stage) [e setFragmentTexture:t atIndex:i]; else [e setVertexTexture:t atIndex:i];
        now.textures[stage][i] = t ? State::Texture{idOf(t->backing->value), t->shaderWrites} : State::Texture{};
    }
    void sam(unsigned stage, unsigned i, NAMDirectSampler* s)
    {
        if (stage) [e setFragmentSamplerState:s atIndex:i]; else [e setVertexSamplerState:s atIndex:i];
        now.samplers[stage][i] = s ? State::Sampler{int(s.descriptor.maxAnisotropy), s.descriptor.lodMinClamp, s.descriptor.lodMaxClamp} : State::Sampler{};
    }
    void view(double x) { [e setViewport:{x, 1, 2, 3, 0, 1}]; now.viewport = {x, 1, 2, 3, 0, 1}; }
    void cut(unsigned x) { [e setScissorRect:{x, 1, 2, 3}]; now.scissor = {int(x), 1, 2, 3}; }
    void blend(float r) { [e setBlendColorRed:r green:1 blue:2 alpha:3]; now.blend = {r, 1, 2, 3}; }
    void reference(uint32_t front) { [e setStencilFrontReferenceValue:front backReferenceValue:9]; now.stencil = {int(front), 9}; }
    void ds(NAMDirectDepthStencil* state)
    {
        [e setDepthStencilState:state];
        const auto native = state ? state->nativeState : piano_render_depth_stencil{.depth_compare = 7};
        std::memcpy(now.depth.data(), &native, sizeof(native));
    }
    void cull(MTLCullMode mode) { [e setCullMode:mode]; now.rasterizer[0] = float(mode); }
    void wait(MTLRenderStages after = MTLRenderStageFragment)
    {
        [e memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:after beforeStages:MTLRenderStageVertex];
        barrier |= uint32_t(MTLBarrierScopeBuffers) | uint32_t(after) << 8 | uint32_t(MTLRenderStageVertex) << 16;
    }
    void expect(const std::string& what)
    {
        changes += now.changes(drawn);
        drawn = now;
        expected.push_back(what + " after" + std::to_string(std::exchange(barrier, 0)) + " word" + std::to_string(firstWord(now)) + " " + now.text());
    }
    void draw(unsigned count = 3)
    {
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:count];
        expect("draw3 0+" + std::to_string(count) + "x1@0 r0 l0");
    }
    void indexed(NAMDirectBuffer* indices, unsigned count = 3, unsigned offset = 0)
    {
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:count indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:offset];
        expect("draw3 0+" + std::to_string(count) + "x1@0 r0 l0 i1 " + viewText(idOf(indices), offset, count * 2));
    }
    void finish()
    {
        entries = gDirectRenderEntries;
        [e endEncoding];
        entries = gDirectRenderEntries - entries;
        bytes = [commands commandArena]->stats().used - bytes;
    }
    // Runs the pass's task; false if it failed.
    bool run()
    {
        replayed = {};
        auto task = std::exchange(commands->task, nil);
        try {
            if (task)
                task();
            return task != nil;
        } catch (const std::exception& error) {
            thrown = error.what();
            return false;
        }
    }
    void compare(long line)
    {
        check(replayed.ended && commands->failure.empty(), commands->failure.empty() ? "the pass is encoded" : commands->failure.c_str(), line);
        check(replayed.queries == queries, "visibility queries", line);
        check(replayed.draws.size() == expected.size(), "number of draws", line);
        for (size_t i = 0; i < std::min(expected.size(), replayed.draws.size()); ++i) {
            check(replayed.draws[i] == expected[i], "a draw's state", line);
            if (replayed.draws[i] != expected[i]) {
                std::fprintf(stderr, "  draw %zu\n  wanted %s\n  found  %s\n", i, expected[i].c_str(), replayed.draws[i].c_str());
                break;
            }
        }
    }
};
// The whole scene: its draws, and as few state calls and entries as its changes allow.
#define SAME(s) do { (s).finish(); check((s).run(), (s).thrown.c_str(), __LINE__); (s).compare(__LINE__); } while (0)
#define LEAST(s) do { \
        SAME(s); \
        check(replayed.states == (s).changes, "one backend call per change", __LINE__); \
        if (replayed.states != (s).changes) \
            std::fprintf(stderr, "  %u changes, %u backend calls\n", (s).changes, replayed.states); \
    } while (0)


// ---- scenes

static NAMDirectBuffer *A, *B, *indices;
static HostTexture *image, *storage;

static void arrange(Scene& s)
{
    s.use(pipeline(1));
    s.vb(0, A);
    s.fb(1, B, 16);
    s.tex(1, 0, image);
    s.sam(1, 0, sampler(2));
    s.view(0);
    s.cut(0);
}

// A caller that sets everything before every draw, and one that goes to another value and back.
static void redundant()
{
    scene = "redundant";
    auto* p = pipeline(1);
    auto* q = pipeline(2);
    auto* s1 = sampler(2);
    auto* less = depth(MTLCompareFunctionLess);
    Scene s;
    for (unsigned i = 0; i < 100; ++i) {
        s.use(q), s.use(p);
        s.vb(0, B), s.vb(0, A);
        s.fb(1, B, 16);
        s.tex(1, 0, storage), s.tex(1, 0, image);
        s.sam(1, 0, s1);
        s.view(1), s.view(0);
        s.cut(1), s.cut(0);
        s.blend(1);
        s.reference(3);
        s.ds(less);
        s.cull(MTLCullModeBack), s.cull(MTLCullModeNone);
        s.indexed(indices, 3, 6 * i % 60);
    }
    LEAST(s);
    CHECK(replayed.handed == 2);   // 100 draws of one state, 64 at once
    CHECK(s.entries == 102);       // the declarations, one state and the draws
    CHECK(s.bytes < 8 * 1024 + sizeof(DirectAmplification));
    std::printf("redundant: %llu entries, %zu arena bytes, %u state calls and %u draw calls to the backend\n",
                (unsigned long long)s.entries, s.bytes, replayed.states, replayed.handed);
}
// One argument differs between two draws, for each kind of state.
static void single()
{
    scene = "one change";
    auto* p = pipeline(2);
    auto* s4 = sampler(4);
    auto* less = depth(MTLCompareFunctionLess);
    auto* never = depth(MTLCompareFunctionNever);
    never->nativeState.depth_write = 0;   // every byte zero, which is not what an encoder begins with
    Scene s;
    arrange(s);
    s.draw();
    const std::vector<std::function<void()>> changes = {
        [&] { s.use(p); }, [&] { s.vb(0, B); }, [&] { s.vb(0, B, 8); }, [&] { s.vb(0, B, 8, 16); }, [&] { s.vb(0, B, 8, 0); },
        [&] { s.vb(0, nil); }, [&] { s.vb(30, A); }, [&] { s.fb(1, B, 32); }, [&] { s.fb(1, nil); }, [&] { s.fb(0, A); },
        [&] { s.tex(1, 0, storage); }, [&] { s.tex(1, 0, nil); }, [&] { s.tex(0, 0, image); }, [&] { s.tex(1, 30, image); },
        [&] { s.sam(1, 0, s4); },
        [&] { [s.e setFragmentSamplerState:s4 lodMinClamp:1 lodMaxClamp:5 atIndex:0]; s.now.samplers[1][0].min = 1; },
        [&] { [s.e setFragmentSamplerState:s4 lodMinClamp:1 lodMaxClamp:2 atIndex:0]; s.now.samplers[1][0].max = 2; }, [&] { s.sam(1, 0, nil); }, [&] { s.sam(0, 15, s4); }, [&] { s.view(5); }, [&] { s.cut(5); },
        [&] { s.blend(-0.0f); }, [&] { s.blend(0.0f); }, [&] { s.reference(7); }, [&] { s.ds(less); }, [&] { s.ds(never); },
        [&] { s.ds(nil); }, [&] { s.cull(MTLCullModeFront); },
        [&] { [s.e setFrontFacingWinding:MTLWindingCounterClockwise]; s.now.rasterizer[1] = 1; },
        [&] { [s.e setTriangleFillMode:MTLTriangleFillModeLines]; s.now.rasterizer[2] = 1; },
        [&] { [s.e setDepthClipMode:MTLDepthClipModeClamp]; s.now.rasterizer[3] = 1; },
        [&] { [s.e setDepthBias:1 slopeScale:2 clamp:3]; s.now.rasterizer[4] = 1; s.now.rasterizer[5] = 2; s.now.rasterizer[6] = 3; },
    };
    for (const auto& change : changes) {
        change();
        s.draw();
    }
    SAME(s);
    CHECK(replayed.states == 7 + changes.size());
    // The first state of an encoder, where nothing is known to be bound.
    Scene first;
    first.use(p);
    first.ds(never);
    first.draw();
    SAME(first);
}
static void offsets()
{
    scene = "offsets";
    Scene s;
    s.use(pipeline(1));
    s.vb(0, A, 0, 24);
    s.fb(2, B);
    s.vb(3, A);
    s.draw();
    [s.e setVertexBufferOffset:48 atIndex:0];   // keeps the stride
    s.now.buffers[0][0].offset = 48;
    s.draw();
    [s.e setVertexBufferOffset:52 attributeStride:20 atIndex:0];
    s.now.buffers[0][0] = {idOf(A), 52, 20};
    [s.e setFragmentBufferOffset:12 atIndex:2];
    s.now.buffers[1][2].offset = 12;
    [s.e setVertexBufferOffset:4 atIndex:3];
    s.now.buffers[0][3].offset = 4;
    s.draw();
    [s.e setFragmentBufferOffset:12 atIndex:2];
    s.draw();
    LEAST(s);
}
// Setting what a new encoder has anyway, and the second encoder of a command buffer, which knows nothing of the first.
static void reset()
{
    scene = "reset";
    Scene s;
    arrange(s);
    s.ds(depth(MTLCompareFunctionLess));
    s.cull(MTLCullModeBack);
    s.blend(1);
    s.reference(1);
    s.draw();
    LEAST(s);
    s.begin();
    s.use(pipeline(3));
    s.vb(1, nil);
    s.tex(1, 1, nil);
    s.sam(1, 1, nil);
    s.ds(nil);
    s.cull(MTLCullModeNone);
    s.draw();
    LEAST(s);
}
// Labels, debug groups and signposts between draws are no state: the draws around them see the same.
static void labels()
{
    scene = "labels";
    Scene s;
    arrange(s);
    s.indexed(indices);
    s.e.label = @"one";
    [s.e pushDebugGroup:@"group"];
    s.indexed(indices, 6);
    [s.e insertDebugSignpost:@"post"];
    s.cut(0);
    [s.e popDebugGroup];
    s.indexed(indices, 9);
    s.e.label = nil;
    CHECK(s.e.label == nil);
    LEAST(s);
    CHECK(replayed.handed == 1);
}
static void barriers()
{
    scene = "barriers";
    Scene s;
    arrange(s);
    s.indexed(indices);
    s.wait();
    s.indexed(indices);
    s.wait(MTLRenderStageVertex);
    s.wait();
    s.vb(0, B);
    s.indexed(indices);
    s.indexed(indices);
    s.wait();   // no draw follows
    LEAST(s);
    CHECK(replayed.barriers == 4 && replayed.barrier);
    CHECK(replayed.handed == 3);
}
// A query nobody draws in still has a result, zero; one that is set twice is one.
static void visibility()
{
    scene = "visibility";
    Scene s;
    s.e->visibilityBuffer = A;
    const auto query = [&](MTLVisibilityResultMode mode, NSUInteger offset) {
        [s.e setVisibilityResultMode:mode offset:offset];
        const uint64_t word = mode ? uint64_t(mode == MTLVisibilityResultModeCounting ? PIANO_RENDER_VISIBILITY_COUNTING
                                                                                      : PIANO_RENDER_VISIBILITY_BOOLEAN) << 32 | offset : 0;
        if (word && word != s.now.visibility)
            s.queries.push_back(word);
        s.now.visibility = word;
    };
    arrange(s);
    query(MTLVisibilityResultModeBoolean, 8);
    query(MTLVisibilityResultModeCounting, 16);
    s.draw();
    query(MTLVisibilityResultModeCounting, 16);
    s.draw();
    query(MTLVisibilityResultModeDisabled, 0);
    s.draw();
    query(MTLVisibilityResultModeCounting, 24);
    SAME(s);
    CHECK(replayed.states == 7 + 4);
}
// The commands of an indirect command buffer change state, wait and draw; the encoder's own state is back afterwards.
static void nested()
{
    scene = "nested";
    auto* own = pipeline(1);
    auto* other = pipeline(5);
    auto* less = depth(MTLCompareFunctionLess);
    auto* icb = [HostIndirect new];
    icb.device = gDevice;
    for (const bool set : {true, false}) {
        Scene s;
        s.use(own);
        s.vb(0, A, 4, 8);
        if (set) {
            s.fb(1, B);
            s.ds(less);
            s.cull(MTLCullModeFront);
        }
        s.draw();
        const State before = s.now;
        Scene* scene = &s;
        icb->commands = ^(id<MTLRenderCommandEncoder> e) {
            auto* outer = std::exchange(scene->e, (NAMDirectRenderEncoder*)e);
            scene->draw(4);   // inherits everything
            scene->use(other);
            scene->vb(0, nil);   // the encoder has something there
            scene->fb(1, A, 8);
            scene->ds(nil);
            scene->cull(MTLCullModeNone);
            scene->wait();
            scene->draw(5);
            scene->fb(1, A, 8);
            scene->draw(6);
            scene->e = outer;
        };
        [s.e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
        const unsigned at = unsigned(s.expected.size());
        s.finish();
        // The commands run at the replay: their draws are expected behind the encoder's first one.
        s.e = nil;
        const auto entries = s.entries;
        CHECK(entries == 4);
        CHECK(s.run());
        s.compare(__LINE__);
        CHECK(at == 1 && s.expected.size() == 4);
        s.begin();
        // The same with a draw behind the execute call.
        s.use(own);
        s.vb(0, A, 4, 8);
        if (set) {
            s.fb(1, B);
            s.ds(less);
            s.cull(MTLCullModeFront);
        }
        s.draw();
        [s.e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
        [s.e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:7];
        s.finish();
        CHECK(s.run());
        s.now = before;
        s.expect("draw3 0+7x1@0 r0 l0");
        s.compare(__LINE__);
    }
}
// The GPU reads a buffer when it runs: what the CPU wrote after the call counts. What Metal copies at the call does not change.
static void late()
{
    scene = "late contents";
    Scene s;
    s.use(pipeline(1));
    auto* data = buffer();
    auto* words = reinterpret_cast<uint32_t*>(data->backing->value.contents().data());
    words[0] = 1;
    s.vb(0, data);
    s.view(0);
    MTLViewport views[2] = {{1, 2, 3, 4, 0, 1}, {5, 6, 7, 8, 0, 1}};
    MTLScissorRect cuts[2] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
    [s.e setViewports:views count:2];
    [s.e setScissorRects:cuts count:2];
    s.now.viewport = {1, 2, 3, 4, 0, 1};
    s.now.scissor = {1, 2, 3, 4};
    views[0].originX = cuts[0].x = 99;
    s.draw();
    words[0] = 2;
    uint32_t inlined = 7;
    [s.e setVertexBytes:&inlined length:4 atIndex:0];
    inlined = 8;
    [s.e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    inlined = 9;
    [s.e setVertexBytes:&inlined length:4 atIndex:0];
    [s.e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    s.finish();
    check(s.run(), s.thrown.c_str(), __LINE__);
    CHECK(replayed.draws.size() == 3);
    CHECK(otherViewports.size() == 1 && otherViewports[0].x == 5 && otherViewports[0].height == 8 &&
          otherViewports[0].scissor_x == 5 && otherViewports[0].scissor_height == 8);
    if (replayed.draws.size() == 3) {
        CHECK(replayed.draws[0].find(" word2 ") != std::string::npos && replayed.draws[0].find(" view,1,2,3,4,0,1 cut,1,2,3,4 ") != std::string::npos);
        CHECK(replayed.draws[1].find(" word7 ") != std::string::npos);
        CHECK(replayed.draws[2].find(" word9 ") != std::string::npos);
    }
}
// Everything a call named lives until the command buffer lets its arena go, also what the stream left out.
static void retention()
{
    scene = "retention";
    __weak id gone[5];
    auto* commands = [HostCommand new];
    @autoreleasepool {
        Scene s;
        commands = s.commands;
        @autoreleasepool {
            auto* p = pipeline(1);
            auto* b = buffer();
            auto* t = texture();
            auto* m = sampler(3);
            auto* unused = buffer();
            gone[0] = p, gone[1] = b, gone[2] = t, gone[3] = m, gone[4] = unused;
            s.use(p);
            s.vb(0, unused);
            s.vb(0, b);
            s.tex(1, 0, t);
            s.sam(1, 0, m);
            s.draw();
        }
        for (id object : gone)
            CHECK(object != nil);
        SAME(s);
        s.e = nil;
        for (id object : gone)
            CHECK(object != nil);
        s.commands = nil;
    }
    commands = nil;
    for (id object : gone)
        CHECK(object == nil);
}
// What the replay refuses fails the command buffer at its place, a draw or not, with the bound pipeline's names.
static void refused()
{
    scene = "refused";
    struct Case { const char* detail; std::function<void(Scene&)> call; };
    const std::vector<Case> cases = {
        {"Direct buffer view exceeds its Metal resource", [](Scene& s) { s.vb(0, A, 256); s.vb(0, A); }},
        {"Direct buffer view exceeds its Metal resource", [](Scene& s) { s.fb(0, A, 300); }},
        {"Metal vertex buffer stride exceeds the native field", [](Scene& s) { s.vb(0, A, 0, NSUInteger(1) << 40); s.vb(0, A); }},
        {"texture slot", [](Scene& s) { [s.e setFragmentTexture:image atIndex:100]; }},
        {"sampler slot", [](Scene& s) { [s.e setFragmentSamplerState:sampler(1) atIndex:20]; }},
        {"Direct sampled texture has no backing", [](Scene& s) {
            auto* bare = texture();
            bare->backing.reset();
            [s.e setFragmentTexture:bare atIndex:0];
            [s.e setFragmentTexture:image atIndex:0]; }},
    };
    for (const auto& one : cases) {
        Scene s;
        arrange(s);
        s.draw();
        one.call(s);
        s.draw();
        s.use(pipeline(2));
        s.draw();
        s.finish();
        CHECK(!s.run());
        CHECK(replayed.draws.size() == 1);
        const auto& found = s.commands->failure;
        const bool named = found.find(one.detail) != std::string::npos && found.find("vs=v1 fs=f1") != std::string::npos;
        CHECK(named);
        if (!named)
            std::fprintf(stderr, "  wanted %s, found %s\n", one.detail, found.c_str());
    }
    // The pass itself, after its draws: the last pipeline is the one that was set last.
    Scene s;
    arrange(s);
    s.draw();
    s.use(pipeline(2));
    lastError = "refuse the pass";
    s.finish();
    lastError = "refuse the pass";
    CHECK(!s.run());
    CHECK(s.commands->failure.find("vs=v2 fs=f2") != std::string::npos);
    // A draw without a pipeline.
    Scene bare;
    bare.vb(0, A);
    bare.draw();
    bare.finish();
    CHECK(!bare.run());
    CHECK(bare.commands->failure.find("render draw issued without a bound pipeline") != std::string::npos);
    // Calls to an ended encoder fail and change nothing.
    for (const auto& call : std::vector<std::function<void(NAMDirectRenderEncoder*)>>{
             [](auto* e) { [e setVertexBufferOffset:4 atIndex:0]; }, [](auto* e) { [e setFragmentBufferOffset:4 atIndex:1]; },
             [](auto* e) { [e setCullMode:MTLCullModeBack]; }, [](auto* e) { [e setScissorRect:{0, 0, 1, 1}]; },
             [](auto* e) { [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; }}) {
        Scene ended;
        arrange(ended);
        ended.draw();
        ended.finish();
        CHECK(ended.commands->failure.empty());
        call(ended.e);
        CHECK(ended.commands->failure.find("already ended") != std::string::npos);
        CHECK(ended.run() && replayed.draws == ended.expected);
    }
}
// An ended encoder does not keep what was bound (run.py has freed memory overwritten).
static void outlived()
{
    scene = "outlived";
    auto* commands = [HostCommand new];
    NAMDirectRenderEncoder* e;
    @autoreleasepool {
        Scene s;
        commands = s.commands;
        s.e->_arena = std::make_shared<piano::direct::DirectCommandArena>();   // goes with the pass's task
        s.vb(0, buffer());
        s.fb(0, buffer());
        s.finish();
        CHECK(s.run());
        e = s.e;
    }
    [e setVertexBufferOffset:4 atIndex:0];
    [e setFragmentBufferOffset:4 atIndex:0];
    CHECK(commands->failure.find("already ended") != std::string::npos);
}
// The count of handles nothing declares (gDirectReach.unreachableDraw): per draw behind a call that sets a pipeline or
// buffers, the same value or not.
static void lookups()
{
    scene = "lookups";
    auto* p = pipeline(1);
    auto handles = std::make_shared<DirectArgumentHandles>();
    handles->places.push_back({0, 0});
    p->argumentHandles[1] = handles;
    auto* arguments = buffer();
    const uint64_t unknown = 0x1234;
    std::memcpy(arguments->backing->value.contents().data(), &unknown, 8);
    Scene s;
    const auto counted = [&] { return uint64_t(gDirectReach.unreachableDraw); };
    const auto start = counted();
    s.use(p);
    s.fb(0, arguments);
    s.indexed(indices);      // counts
    s.indexed(indices);
    s.fb(0, arguments);
    s.indexed(indices);      // counts
    s.vb(0, A);
    s.indexed(indices);      // the fragment stage's have not been set
    s.use(p);
    s.draw();                // counts
    s.draw();
    LEAST(s);
    CHECK(counted() - start == 3);
}
static void amplified()
{
    scene = "amplification";
    Scene s;
    s.use(pipeline(1));
    const MTLViewport views[2] = {{1, 0, 1, 1, 0, 1}, {2, 0, 1, 1, 0, 1}};
    const MTLScissorRect cuts[2] = {{1, 0, 1, 1}, {2, 0, 1, 1}};
    [s.e setViewports:views count:2];
    [s.e setScissorRects:cuts count:2];
    s.now.viewport = {1, 0, 1, 1, 0, 1};
    s.now.scissor = {1, 0, 1, 1};
    const MTLVertexAmplificationViewMapping mappings[2] = {{0, 3}, {1, 4}};
    [s.e setVertexAmplificationCount:2 viewMappings:mappings];
    for (unsigned draw = 0; draw < 2; ++draw) {
        [s.e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        for (unsigned a = 0; a < 2; ++a) {
            const State back = s.now;
            s.now.pipeline = 101;
            s.now.amplification = {a, a + 3};
            s.now.viewport[0] = s.now.scissor[0] = a + 1;
            s.expect("draw3 0+3x1@0 r0 l0");
            s.now = back;
        }
        s.vb(0, A);
    }
    [s.e setVertexAmplificationCount:1 viewMappings:nullptr];
    s.draw();
    // Another count or another second rectangle is a change, the same ones are not.
    [s.e setViewports:views count:2];
    [s.e setScissorRects:cuts count:1];
    s.draw();
    SAME(s);
    const auto before = replayed.states;
    CHECK(before > 0);
    // A viewport without a rectangle shows whole.
    CHECK(otherViewports.size() == 1 && otherViewports[0].x == 2 && !otherViewports[0].scissor_x &&
          otherViewports[0].scissor_width == INT32_MAX);
}
// Back to one viewport: the others are gone.
static void fewer()
{
    scene = "fewer viewports";
    Scene s;
    s.use(pipeline(1));
    const MTLViewport views[2] = {{1, 0, 1, 1, 0, 1}, {2, 0, 1, 1, 0, 1}};
    [s.e setViewports:views count:2];
    s.now.viewport = {1, 0, 1, 1, 0, 1};
    s.draw();
    s.view(3);
    s.draw();
    SAME(s);
    CHECK(otherViewports.empty());
}
// Runs of indexed draws, and what ends one.
static void runs()
{
    scene = "indexed runs";
    Scene s;
    arrange(s);
    for (unsigned i = 0; i < 130; ++i)
        s.indexed(indices, 3 + i % 4, 2 * (i % 7));
    s.draw();
    s.indexed(indices);
    s.vb(0, B);
    s.indexed(indices);
    s.vb(0, B);
    s.indexed(indices);
    LEAST(s);
    CHECK(replayed.handed == 3 + 1 + 1 + 1);
}
static void others()
{
    scene = "indirect and patches";
    Scene s;
    arrange(s);
    [s.e drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:B indirectBufferOffset:16];
    s.expect("draw3 0+0x0@0 r0 l0 args " + viewText(idOf(B), 16, 16) + " of none");
    s.vb(0, A, 4);
    [s.e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:8
                indirectBuffer:B indirectBufferOffset:20];
    s.expect("draw3 0+0x0@0 r0 l0 args " + viewText(idOf(B), 20, 20) + " of " + viewText(idOf(indices), 8, 248));
    s.cut(4);
    [s.e setTessellationFactorBuffer:A offset:8 instanceStride:4];
    [s.e setTessellationFactorScale:2];
    [s.e drawPatches:3 patchStart:1 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
    s.expect("patches 1+2x1 factors " + viewText(idOf(A), 8, 248) + "/4*2");
    // State no draw uses is nothing to the backend.
    s.vb(0, B);
    s.cull(MTLCullModeBack);
    LEAST(s);
}

int main()
{
    @autoreleasepool {
        directrecord::gGate = directrecord::kOff;
        gDirectDeviceState = new DirectDeviceState;
        auto& state = *gDirectDeviceState;
        state.worker = dispatch_queue_create("record.worker", DISPATCH_QUEUE_SERIAL);
        state.cleanup = dispatch_queue_create("record.cleanup", DISPATCH_QUEUE_SERIAL);
        state.callbacks = dispatch_queue_create("record.callbacks", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(state.worker, &state.worker, &state, nullptr);
        alignas(render::MetalBackend) static std::byte backend[sizeof(render::MetalBackend)];
        state.backend.reset(reinterpret_cast<render::MetalBackend*>(backend));   // for good, as the state
        state.backend->render = reinterpret_cast<piano_render_engine*>(engineStorage);
        piano::direct::set_failure_test_hooks(nullptr, [](const auto&) noexcept {});
        gDevice = (id<MTLDevice>)[NSObject new];
        A = buffer(), B = buffer(), indices = buffer();
        image = texture(), storage = texture(true);
        redundant();
        single();
        offsets();
        reset();
        labels();
        barriers();
        visibility();
        nested();
        late();
        retention();
        refused();
        outlived();
        lookups();
        amplified();
        fewer();
        runs();
        others();
        std::printf("%u checks, %u failures, 0 skips\n", checks, failures);
        return failures != 0;
    }
}
