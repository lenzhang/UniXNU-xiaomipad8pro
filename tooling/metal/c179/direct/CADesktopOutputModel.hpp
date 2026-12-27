/* SPDX-License-Identifier: MIT */
// The output model of CADesktopHost: what the last frame of a scenario draws, read where the driver's work ends.
//
// The host mock runs no shaders, so the pixels of the final surface do not exist on this Mac. What does exist is what
// the Direct device handed the kernel: every render draw (its colour attachment, scissor, viewport, blend and the
// textures its fragment stage samples: RenderDrawRecord) and every compute dispatch (its grid and its images), decoded
// from the PM4 by the mock. The model keeps two streams per frame and holds them equal:
//
//   Core Animation's stream  (the census: every call on a Direct encoder, in order)
//   the kernel's stream      (the mock's records, in submission order)
//
// A frame passes when each Core Animation draw and dispatch has a kernel twin with the same target, footprint, blend,
// bindings and grid (so the stream the content checks read is the one the GPU would have executed), and when the content
// checks hold on that stream: the wallpaper is painted from the wallpaper texture where the scene shows it, the dock's
// glass is a blurred texture made this frame from the desktop content, no region is left to an earlier frame, and no
// draw samples a private texture nothing wrote this frame.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "DirectBundleHost.hpp"

namespace om {

struct Rect {
    double x = 0, y = 0, w = 0, h = 0;   // Metal texture space: rows from the top of the surface
    bool empty() const { return w <= 0 || h <= 0; }
};
static inline Rect intersect(const Rect &a, const Rect &b) {
    const double x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const double x1 = std::min(a.x + a.w, b.x + b.w), y1 = std::min(a.y + a.h, b.y + b.h);
    return {x0, y0, x1 - x0, y1 - y0};
}
static inline bool covers(const Rect &r, double px, double py) {
    return !r.empty() && px >= r.x && py >= r.y && px < r.x + r.w && py < r.y + r.h;
}

struct Texture {
    uint64_t address = 0;
    uint32_t width = 0, height = 0;
    bool cpuOwned = false;     // shared or memoryless storage: Core Animation filled it on the CPU (an upload)
    bool privateStorage = false;
};

enum class Kind { pass, draw, dispatch };
struct Op {
    Kind kind = Kind::draw;
    uint64_t serial = 0;
    // pass: its colour attachment 0
    uint64_t attachment = 0;
    MTLLoadAction load = MTLLoadActionDontCare;
    bool stores = false;
    // draw
    uint64_t target = 0;
    Rect viewport, scissor;
    bool blend = false, opaqueWrite = false;
    uint64_t count = 1, instances = 1;        // the draw's vertices (indices) and instances: zero makes it a no-op
    const char *selector = "";
    std::vector<uint64_t> sampled;          // fragment textures bound since the encoder's previous draw, by address
    std::vector<uint64_t> fragments;         // every fragment texture bound on the encoder so far
    std::string functions;                  // "vertex/fragment"
    // dispatch
    std::string function;
    uint64_t threads[3] = {0, 0, 0}, local[3] = {0, 0, 0};
    bool byGroups = false;
    uint64_t imageblock[2] = {0, 0};
    std::vector<std::pair<uint64_t, int>> bound;   // texture address, Metal texture index
    std::vector<uint64_t> writes;           // the bound textures a shader may write (a write usage)
};

static std::mutex gLock;
static std::map<uint64_t, Texture> gTextures;
static std::map<uint64_t, __strong id<MTLTexture>> gObjects;   // the Direct texture of each address
static std::vector<Op> gOps;                        // Core Animation's stream of the frame being rendered
static std::vector<Op> gFrameOps;                   // the previous frame's stream
// The encoder state Core Animation has set for its next draw or dispatch.
static Op gEncoder;
// The bindings Core Animation made since the previous draw or dispatch of the encoder: the ones that draw uses.
static std::vector<uint64_t> gFreshSampled, gFreshWrites;
static std::vector<std::pair<uint64_t, int>> gFreshBound;
static std::vector<Op> gPasses;                     // open render passes, outermost first
static uint64_t gSerial = 0;
struct PipelineInfo { bool blend = false, opaqueWrite = false; std::string functions; bool blur = false; };
static std::map<uintptr_t, PipelineInfo> gPipelines;          // a render pipeline state: its attachment 0 blend and names
static std::map<uintptr_t, std::string> gComputePipelines;    // a compute pipeline state: its function's name
static uint64_t gWallpaper = 0, gSurface = 0;       // addresses: the wallpaper image's texture, the final surface
static std::vector<Rect> gOccluders;                // layer space (rows from the top of the desktop), last frame
static Rect gDock;                                  // texture space; empty without a backdrop
static Rect gVacated;                               // texture space: what the moved window left behind
static int gW = 0, gH = 0;
static bool gDirect = false;
static std::set<uint64_t> gProducedEver;              // private textures a pass or dispatch wrote since the run began
static bool gBlurShaders = false;                   // the fragment blur pipelines were made
// What the frame checks found, for the host's lines.
struct Result {
    int draws = 0, kernelDraws = 0, dispatches = 0, kernelDispatches = 0;
    int mismatches = 0, undefined = 0, oddTextures = 0;
    std::string first;
    bool wallpaper = false, glass = false, repainted = false, surfaceDefined = false;
    bool wallpaperDrawn = false, glassDrawn = false;   // the frame painted the wallpaper, drew over the dock
    int glassFrames = 0;
    std::string path = "none", glassPath;
    int wallpaperProbes = 0, vacatedProbes = 0, privateTextures = 0;
};
static Result gResult;

static uint64_t addressOf(id object) {
    if (!object) return 0;
    const SEL selector = sel_registerName("gpuAddress");
    if (![object respondsToSelector:selector]) return 0;
    return ((uint64_t (*)(id, SEL))objc_msgSend)(object, selector);
}

// The registered Direct textures, for the host's content probes (the wallpaper's bytes, for one).
static std::vector<__strong id<MTLTexture>> textures() {
    std::vector<__strong id<MTLTexture>> out;
    std::lock_guard<std::mutex> lock(gLock);
    for (const auto &entry : gObjects) out.push_back(entry.second);
    return out;
}
static void texture(id object) {
    if (![object conformsToProtocol:@protocol(MTLTexture)]) return;
    id<MTLTexture> t = object;
    const uint64_t address = addressOf(t);
    if (!address) return;
    std::lock_guard<std::mutex> lock(gLock);
    gObjects[address] = t;
    Texture &entry = gTextures[address];
    entry.address = address;
    entry.width = uint32_t(t.width);
    entry.height = uint32_t(t.height);
    entry.privateStorage = t.storageMode == MTLStorageModePrivate;
    entry.cpuOwned = !entry.privateStorage;
}

// The scalar lanes of a struct argument (MTLSize, MTLViewport, CGRect), read with NSInvocation's getter.
static int lanes(NSInvocation *inv, NSUInteger index, double *out, int capacity) {
    const char *type = [inv.methodSignature getArgumentTypeAtIndex:index];
    NSUInteger bytes = 0, alignment = 0;
    const char *top = strchr(type, '=');
    if (type[0] != '{' || !top) return 0;
    NSGetSizeAndAlignment(type, &bytes, &alignment);
    if (!bytes || bytes > 128 || alignment > 16) return 0;
    alignas(16) static thread_local uint8_t buffer[128];
    memset(buffer, 0, sizeof buffer);
    [inv getArgument:buffer atIndex:index];
    const uint8_t *v = buffer;
    int n = 0;
    const auto walk = [&](const auto &self, const char *&p) -> void {
        while (*p && *p != '}') {
            if (*p == '"') { ++p; while (*p && *p != '"') ++p; if (*p) ++p; continue; }
            if (*p == '{' || *p == '(') { while (*p && *p != '=') ++p; ++p; self(self, p); continue; }
            const char c = *p++;
            while (*p >= '0' && *p <= '9') ++p;
            if (n == capacity) return;
            switch (c) {
                case 'Q': case 'q': { uint64_t x = 0; memcpy(&x, v, 8); v += 8; out[n++] = double(x); break; }
                case 'd': { double x = 0; memcpy(&x, v, 8); v += 8; out[n++] = x; break; }
                case 'f': { float x = 0; memcpy(&x, v, 4); v += 4; out[n++] = x; break; }
                case 'I': case 'i': case 'L': case 'l': { uint32_t x = 0; memcpy(&x, v, 4); v += 4; out[n++] = double(x); break; }
                default: break;   // a lane this model does not read
            }
        }
        if (*p == '}') ++p;
    };
    ++top;
    walk(walk, top);
    return n;
}

} // namespace om

namespace om {

// ---- capture: Core Animation's stream, from the census (every call on a Direct encoder) -------------------------

inline void pass(MTLRenderPassDescriptor *descriptor) {
    std::lock_guard<std::mutex> lock(gLock);
    Op op;
    op.kind = Kind::pass;
    op.serial = ++gSerial;
    auto *attachment = descriptor.colorAttachments[0];
    op.attachment = addressOf(attachment.texture);
    op.target = op.attachment;
    op.load = attachment.loadAction;
    op.stores = attachment.storeAction != MTLStoreActionDontCare;
    gOps.push_back(op);
    gPasses.push_back(op);
    gEncoder = Op{};
    gEncoder.target = op.attachment;
    gFreshSampled.clear();
}
inline void encoderEnded() {
    std::lock_guard<std::mutex> lock(gLock);
    if (!gPasses.empty()) gPasses.pop_back();
    gEncoder = Op{};
    gFreshSampled.clear();
    gFreshBound.clear();
    gFreshWrites.clear();
}
inline void encoderStarted() {
    std::lock_guard<std::mutex> lock(gLock);
    gEncoder = Op{};
    gFreshSampled.clear();
    gFreshBound.clear();
    gFreshWrites.clear();
}
// The device returned a render pipeline state for a descriptor: what its attachment 0 does (the SDK's protocol for
// the state does not name these, so they are read from the descriptor Core Animation handed over).
inline void pipelineCreated(id state, MTLRenderPipelineDescriptor *descriptor) {
    if (!state) return;
    std::lock_guard<std::mutex> lock(gLock);
    PipelineInfo info;
    auto *attachment = descriptor.colorAttachments[0];
    info.blend = attachment.blendingEnabled;
    // A draw that replaces what was under it: no blend, or the premultiplied over an opaque source fills
    // (the model cannot see a source's alpha; it names this a repaint, not proof of opacity).
    const bool over = attachment.sourceRGBBlendFactor == MTLBlendFactorOne && attachment.destinationRGBBlendFactor == MTLBlendFactorOneMinusSourceAlpha &&
                      attachment.sourceAlphaBlendFactor == MTLBlendFactorOne && attachment.destinationAlphaBlendFactor == MTLBlendFactorOneMinusSourceAlpha;
    info.opaqueWrite = attachment.writeMask == MTLColorWriteMaskAll && (!info.blend || over);
    const std::string vertex = descriptor.vertexFunction.name.UTF8String ?: "", fragment = descriptor.fragmentFunction.name.UTF8String ?: "";
    info.functions = vertex + "/" + fragment;
    info.blur = vertex.find("blur") != std::string::npos || fragment.find("blur") != std::string::npos;
    gBlurShaders |= info.blur;
    gPipelines[(uintptr_t)(__bridge void *)state] = info;
}
inline void computePipelineCreated(id state, NSString *name) {
    if (!state) return;
    std::lock_guard<std::mutex> lock(gLock);
    gComputePipelines[(uintptr_t)(__bridge void *)state] = name.UTF8String ?: "?";
}
inline void pipeline(id state) {
    std::lock_guard<std::mutex> lock(gLock);
    const auto found = gPipelines.find((uintptr_t)(__bridge void *)state);
    if (found == gPipelines.end()) return;
    gEncoder.blend = found->second.blend;
    gEncoder.opaqueWrite = found->second.opaqueWrite;
    gEncoder.functions = found->second.functions;
}
inline void viewport(NSInvocation *inv, NSUInteger index) {
    double v[8];
    if (lanes(inv, index, v, 8) < 4) return;
    std::lock_guard<std::mutex> lock(gLock);
    gEncoder.viewport = {v[0], v[1], v[2], v[3]};
}
inline void scissor(NSInvocation *inv, NSUInteger index) {
    double v[8];
    if (lanes(inv, index, v, 8) < 4) return;
    std::lock_guard<std::mutex> lock(gLock);
    gEncoder.scissor = {v[0], v[1], v[2], v[3]};
}
inline void fragmentTexture(id object) {
    if (![object conformsToProtocol:@protocol(MTLTexture)]) return;
    texture(object);
    const uint64_t address = addressOf(object);
    if (!address) return;
    std::lock_guard<std::mutex> lock(gLock);
    if (std::find(gEncoder.sampled.begin(), gEncoder.sampled.end(), address) == gEncoder.sampled.end())
        gEncoder.sampled.push_back(address);
    if (std::find(gFreshSampled.begin(), gFreshSampled.end(), address) == gFreshSampled.end())
        gFreshSampled.push_back(address);
}
inline void draw(NSInvocation *inv) {
    const char *selector = sel_getName(inv.selector);
    const auto number = [&](NSUInteger index) -> uint64_t {
        uint64_t value = 1;
        if (index < inv.methodSignature.numberOfArguments && [inv.methodSignature getArgumentTypeAtIndex:index][0] != '@')
            [inv getArgument:&value atIndex:index];
        return value;
    };
    const bool indexed = strstr(selector, "Indexed") != nullptr;
    std::lock_guard<std::mutex> lock(gLock);
    Op op = gEncoder;
    op.selector = selector;
    op.count = number(indexed ? 3 : 4);
    op.instances = inv.methodSignature.numberOfArguments >= (indexed ? 8u : 6u) ? number(indexed ? 7 : 5) : 1;
    op.kind = Kind::draw;
    op.serial = ++gSerial;
    if (!gPasses.empty()) op.target = gPasses.back().attachment;
    op.fragments = gEncoder.sampled;
    op.sampled = gFreshSampled.empty() ? gEncoder.sampled : gFreshSampled;
    gFreshSampled.clear();
    gOps.push_back(op);
}
inline void computePipeline(id state) {
    std::lock_guard<std::mutex> lock(gLock);
    const auto found = gComputePipelines.find((uintptr_t)(__bridge void *)state);
    if (found != gComputePipelines.end()) gEncoder.function = found->second;
}
inline void computeTexture(id object, NSUInteger index) {
    if (![object conformsToProtocol:@protocol(MTLTexture)]) return;
    texture(object);
    const uint64_t address = addressOf(object);
    if (!address) return;
    id<MTLTexture> t = object;
    const bool writable = (t.usage & (MTLTextureUsageShaderWrite | MTLTextureUsage(0x10000))) != 0;
    std::lock_guard<std::mutex> lock(gLock);
    gEncoder.bound.emplace_back(address, int(index));
    gFreshBound.emplace_back(address, int(index));
    if (writable && std::find(gEncoder.writes.begin(), gEncoder.writes.end(), address) == gEncoder.writes.end())
        gEncoder.writes.push_back(address);
    if (writable && std::find(gFreshWrites.begin(), gFreshWrites.end(), address) == gFreshWrites.end())
        gFreshWrites.push_back(address);
}
inline void imageblock(NSInvocation *inv, NSUInteger index) {
    double v[8];
    if (lanes(inv, index, v, 8) < 2) return;
    std::lock_guard<std::mutex> lock(gLock);
    gEncoder.imageblock[0] = uint64_t(v[0]);
    gEncoder.imageblock[1] = uint64_t(v[1]);
}
inline void dispatch(NSInvocation *inv, NSUInteger grid, NSUInteger local) {
    double a[8], b[8];
    if (lanes(inv, grid, a, 8) < 3 || lanes(inv, local, b, 8) < 3) return;
    std::lock_guard<std::mutex> lock(gLock);
    Op op = gEncoder;
    op.kind = Kind::dispatch;
    op.serial = ++gSerial;
    for (int i = 0; i < 3; i++) {
        op.threads[i] = uint64_t(a[i]);
        op.local[i] = uint64_t(b[i]);
    }
    op.byGroups = strstr(sel_getName(inv.selector), "Threadgroups") != nullptr;
    op.bound = gFreshBound.empty() ? gEncoder.bound : gFreshBound;
    op.writes = gFreshBound.empty() ? gEncoder.writes : gFreshWrites;
    // CA's two-image blur and downsample kernels read slot 0 and write slot 1.
    // Both intermediates have write usage across the frame. Counting slot 0
    // as another output loses the dependency on the preceding dispatch.
    if (op.bound.size() == 2 && (op.function.find("downsample_") == 0 || op.function.find("narrow_blur_") == 0)) {
        const auto &a = op.bound[0], &b = op.bound[1];
        const auto &src = a.second == 0 ? a : b, &dst = a.second == 0 ? b : a;
        if (src.second == 0 && dst.second == 1 && src.first != dst.first &&
            std::find(op.writes.begin(), op.writes.end(), dst.first) != op.writes.end())
            op.writes = {dst.first};
    }
    gFreshBound.clear();
    gFreshWrites.clear();
    gOps.push_back(op);
}

// ---- the scene, from the host (texture space unless named) -----------------------------------------------------------

inline void scene(int width, int height, id<MTLTexture> surface, uint64_t wallpaper, Rect dock, Rect vacated,
                  const std::vector<Rect> &occluders) {
    std::lock_guard<std::mutex> lock(gLock);
    gW = width;
    gH = height;
    gSurface = addressOf(surface);
    gWallpaper = wallpaper;
    gDock = dock;
    gVacated = vacated;
    gOccluders = occluders;
}
// A layer-space rect (rows from the top of the desktop) in texture space: CARenderer writes the surface with its
// first row at the desktop's bottom (the host reads its pixels with the same flip).
inline Rect flipped(double x, double y, double w, double h, int height) {
    return {x, double(height) - y - h, w, h};
}

// ---- the kernel's stream -------------------------------------------------------------------------------------------

template<class T> static size_t kernelRecords(const char *name, std::vector<T> &out) {
    using Read = size_t (*)(T *, size_t);
    const auto read = reinterpret_cast<Read>(dlsym(RTLD_DEFAULT, name));
    if (!read) return 0;
    const size_t total = read(nullptr, 0);
    out.resize(total);
    if (total) read(out.data(), total);
    return total;
}
static void rearmKernel() {
    using Rearm = void (*)(bool);
    const auto rearm = reinterpret_cast<Rearm>(dlsym(RTLD_DEFAULT, "piano_phase3_host_record_kernel"));
    if (rearm) rearm(true);
}

// Before the first frame: the kernel's records start empty.
inline void start() {
    gDirect = dlsym(RTLD_DEFAULT, "piano_phase3_host_record_kernel") != nullptr;
    rearmKernel();
}

// A byte per texel of one texture: what the frame's opaque draws have repainted.
struct Cover {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> texels;
    Cover() = default;
    Cover(uint32_t w, uint32_t h) : width(w), height(h), texels(size_t(w) * h) {}
    void add(const Rect &r) {
        if (!width) return;
        const int x0 = std::max(0, int(std::floor(r.x))), y0 = std::max(0, int(std::floor(r.y)));
        const int x1 = std::min(int(width), int(std::ceil(r.x + r.w))), y1 = std::min(int(height), int(std::ceil(r.y + r.h)));
        if (x1 <= x0) return;
        for (int y = y0; y < y1; y++) memset(texels.data() + size_t(y) * width + x0, 1, size_t(x1 - x0));
    }
    bool at(double px, double py) const {
        if (!width) return false;
        const int x = int(px), y = int(py);
        return x >= 0 && y >= 0 && x < int(width) && y < int(height) && texels[size_t(y) * width + x];
    }
    size_t missing(const Rect &r) const {
        if (!width) return 0;
        size_t n = 0;
        const int x0 = std::max(0, int(std::floor(r.x))), y0 = std::max(0, int(std::floor(r.y)));
        const int x1 = std::min(int(width), int(std::ceil(r.x + r.w))), y1 = std::min(int(height), int(std::ceil(r.y + r.h)));
        for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) n += !texels[size_t(y) * width + x];
        return n;
    }
};

static Rect whole(uint64_t target, const std::map<uint64_t, Texture> &textures) {
    const auto t = textures.find(target);
    if (t != textures.end() && t->second.width) return {0, 0, double(t->second.width), double(t->second.height)};
    return {0, 0, double(gW), double(gH)};
}
static std::string hex(uint64_t value) {
    char b[24];
    snprintf(b, sizeof b, "%llx", (unsigned long long)value);
    return b;
}
static std::string text(const Rect &r) {
    char b[96];
    snprintf(b, sizeof b, "(%g,%g %gx%g)", r.x, r.y, r.w, r.h);
    return b;
}
static std::string where(const Op &op) {
    return "draw " + std::to_string(op.serial) + " " + op.functions + " target=0x" + hex(op.target) + " sc=" + text(op.scissor);
}

// One frame: Core Animation's stream against the kernel's, then (on the last frame) what the stream draws.
// `damage` is the region Core Animation was asked to update, `probes` the texels that show the wallpaper in this
// scene and `vacated` those of them that the moved window covered a frame earlier (all texture space).
inline Result frame(bool last, const Rect &damage, const std::vector<std::pair<double, double>> &probes,
                    const std::vector<std::pair<double, double>> &vacated) {
    Result r;
    std::vector<Op> ops;
    std::map<uint64_t, Texture> textures;
    {
        std::lock_guard<std::mutex> lock(gLock);
        ops.swap(gOps);
        textures = gTextures;
    }
    std::vector<DirectHostKernelDraw> kernelDraws;
    std::vector<DirectHostKernelDispatch> kernelDispatches;
    if (gDirect) {
        kernelRecords("piano_phase3_host_kernel_draws", kernelDraws);
        kernelRecords("piano_phase3_host_kernel_dispatches", kernelDispatches);
        rearmKernel();
        std::stable_sort(kernelDraws.begin(), kernelDraws.end(), [](const auto &a, const auto &b) { return a.ordinal < b.ordinal; });
        std::stable_sort(kernelDispatches.begin(), kernelDispatches.end(), [](const auto &a, const auto &b) { return a.ordinal < b.ordinal; });
    }
    std::vector<const Op *> draws, dispatches;
    for (auto &op : ops) {
        if (op.scissor.empty()) op.scissor = whole(op.target, textures);
        if (op.viewport.empty()) op.viewport = whole(op.target, textures);
        if (op.kind == Kind::draw && op.count && op.instances) draws.push_back(&op);   // an empty draw reaches no kernel
        else if (op.kind == Kind::dispatch) dispatches.push_back(&op);
    }
    if (getenv("WSDRAG_MODEL_DEBUG")) {
        for (size_t i = 0; i < ops.size() && i < 140; i++) {
            const Op &op = ops[i];
            if (op.kind == Kind::pass) printf("model-debug pass target=0x%llx load=%d\n", (unsigned long long)op.attachment, int(op.load));
            else if (op.kind == Kind::draw) printf("model-debug ca %zu %s count=%llu inst=%llu blend=%d target=0x%llx vp=%s sc=%s fn=%s sampled=%zu\n", i, op.selector,
                (unsigned long long)op.count, (unsigned long long)op.instances, int(op.blend), (unsigned long long)op.target, text(op.viewport).c_str(), text(op.scissor).c_str(), op.functions.c_str(), op.sampled.size());
        }
        for (size_t i = 0; i < ops.size(); i++) {
            const Op &op = ops[i];
            if (op.kind != Kind::dispatch) continue;
            printf("model-debug dispatch %zu %s", i, op.function.c_str());
            for (const auto &b : op.bound)
                printf(" %s0x%llx", std::find(op.writes.begin(), op.writes.end(), b.first) != op.writes.end() ? "write:" : "", (unsigned long long)b.first);
            printf("\n");
        }
        for (size_t i = 0; i < kernelDraws.size() && i < 140; i++) {
            const auto &k = kernelDraws[i];
            printf("model-debug kernel %zu target=0x%llx sc=[%d,%d %d,%d] vp=[%g,%g %g,%g] blend=%u mask=%u op=%u verts=%u sampled=%u", i, (unsigned long long)k.target,
                   k.scissor[0], k.scissor[1], k.scissor[2], k.scissor[3], k.viewport[0], k.viewport[1], k.viewport[2], k.viewport[3], k.blendReadsDest, k.writeMask, k.opcode, k.vertices, k.sampledCount);
            for (unsigned s = 0; s < k.sampledCount; s++) printf(" %llx", (unsigned long long)k.sampled[s]);
            printf("\n");
        }
        for (const auto &kv : textures) printf("model-debug texture 0x%llx %ux%u private=%d cpu=%d\n", (unsigned long long)kv.first, kv.second.width, kv.second.height, int(kv.second.privateStorage), int(kv.second.cpuOwned));
    }
    r.draws = int(draws.size());
    r.kernelDraws = int(kernelDraws.size());
    r.dispatches = int(dispatches.size());
    r.kernelDispatches = int(kernelDispatches.size());
    const auto fail = [&](const std::string &why) { if (r.mismatches++ == 0) r.first = why; };
    // Each Core Animation draw has a kernel twin: the same attachment, footprint, blend and fragment textures.
    for (size_t i = 0; i < std::max(draws.size(), kernelDraws.size()) && r.mismatches < 20; i++) {
        if (i >= draws.size() || i >= kernelDraws.size()) {
            fail("draw count: Core Animation " + std::to_string(draws.size()) + ", kernel " + std::to_string(kernelDraws.size()));
            break;
        }
        const Op &op = *draws[i];
        const auto &k = kernelDraws[i];
        const Rect a = intersect(op.scissor, op.viewport);
        const Rect b = {double(k.scissor[0]), double(k.scissor[1]), double(k.scissor[2]), double(k.scissor[3])};
        const auto near = [](double x, double y) { return std::fabs(x - y) <= 1.01; };
        if (op.target != k.target) fail(where(op) + ": the kernel drew to 0x" + hex(k.target));
        if (!near(a.x, b.x) || !near(a.y, b.y) || !near(a.w, b.w) || !near(a.h, b.h))
            fail(where(op) + ": the kernel's window scissor is " + text(b));
        const auto vw = std::minmax({k.viewport[0], k.viewport[2]}), vh = std::minmax({k.viewport[1], k.viewport[3]});
        if (vw.first > op.viewport.x + 0.51 || vw.second < op.viewport.x + op.viewport.w - 0.51 ||
            vh.first > op.viewport.y + 0.51 || vh.second < op.viewport.y + op.viewport.h - 0.51)
            fail(where(op) + ": the kernel's viewport is [" + std::to_string(vw.first) + "," + std::to_string(vw.second) + "]x[" +
                 std::to_string(vh.first) + "," + std::to_string(vh.second) + "] for " + text(op.viewport));
        if (bool(k.blendReadsDest & 1) != op.blend)
            fail(where(op) + ": the kernel's blend " + std::string(k.blendReadsDest & 1 ? "reads" : "does not read") + " the destination");
        // Information, not a verdict: a descriptor heap is reused without being cleared, so behind a draw's own
        // descriptors the mock can read a stale one (a texture of an earlier draw). Counted, printed, not failed.
        for (unsigned s = 0; s < k.sampledCount; s++)
            r.oddTextures += std::find(op.fragments.begin(), op.fragments.end(), k.sampled[s]) == op.fragments.end();
    }
    // Each Core Animation dispatch has a kernel twin: the same grid and the same images.
    for (size_t i = 0; i < std::max(dispatches.size(), kernelDispatches.size()) && r.mismatches < 20; i++) {
        if (i >= dispatches.size() || i >= kernelDispatches.size()) {
            fail("dispatch count: Core Animation " + std::to_string(dispatches.size()) + ", kernel " + std::to_string(kernelDispatches.size()));
            break;
        }
        const Op &op = *dispatches[i];
        const auto &k = kernelDispatches[i];
        const auto extent = [&](int axis) { return op.byGroups ? op.threads[axis] * op.local[axis] : op.threads[axis]; };
        for (int axis = 0; axis < 3; axis++) {
            if (extent(axis) != uint64_t(k.groups[axis]) * k.local[axis]) {
                fail("dispatch " + op.function + ": the kernel got " + std::to_string(k.groups[0]) + "x" + std::to_string(k.groups[1]) + "x" +
                     std::to_string(k.groups[2]) + " groups of " + std::to_string(k.local[0]) + "x" + std::to_string(k.local[1]) + "x" +
                     std::to_string(k.local[2]) + " for " + std::to_string(extent(0)) + "x" + std::to_string(extent(1)) + "x" +
                     std::to_string(extent(2)) + (op.byGroups ? " in groups" : " threads"));
                break;
            }
        }
        for (const auto &binding : op.bound) {
            bool found = false;
            const auto t = textures.find(binding.first);
            for (unsigned s = 0; s < k.imageCount && !found; s++)
                found = k.images[s].address == binding.first &&
                        (t == textures.end() || (k.images[s].width == t->second.width && k.images[s].height == t->second.height));
            if (!found) fail("dispatch " + op.function + ": the kernel's descriptor heap lacks texture 0x" + hex(binding.first));
        }
    }
    if (!last) return r;

    // ---- what the last frame draws ----------------------------------------------------------------------------------
    const auto isPrivate = [&](uint64_t address) {
        const auto t = textures.find(address);
        return t != textures.end() && t->second.privateStorage && address != gSurface;
    };
    std::set<uint64_t> producedEver, produced;   // what wrote a texture this frame, and since the run began
    std::set<uint64_t> defined;                   // what a clear wrote, or an earlier frame already held
    { std::lock_guard<std::mutex> lock(gLock); defined = gProducedEver; }
    std::map<uint64_t, size_t> order;         // a texture this frame wrote: the index of the first op that wrote it
    Cover cover{uint32_t(gW), uint32_t(gH)};
    bool computeInFrame = false, backdropKernel = false;
    std::string undefinedExample;
    const auto note = [&](uint64_t address, size_t index) {
        produced.insert(address);
        producedEver.insert(address);
        if (!order.count(address)) order[address] = index;
    };
    for (size_t i = 0; i < ops.size(); i++) {
        const Op &op = ops[i];
        if (op.kind == Kind::pass) {
            note(op.attachment, i);
            if (op.load == MTLLoadActionClear) defined.insert(op.attachment);   // the driver clears the whole attachment
        } else if (op.kind == Kind::draw) {
            for (uint64_t address : op.sampled)
                if (isPrivate(address) && !defined.count(address) && !produced.count(address) && r.undefined++ == 0)
                    undefinedExample = where(op) + " samples private texture 0x" + hex(address) + " that nothing wrote this frame";
            if (op.target == gSurface && op.opaqueWrite) cover.add(intersect(op.scissor, op.viewport));
        } else {
            computeInFrame = true;
            backdropKernel |= op.function.find("backdrop") != std::string::npos;
            const auto extent = [&](int axis) { return op.byGroups ? op.threads[axis] * op.local[axis] : op.threads[axis]; };
            for (const auto &binding : op.bound) {
                const bool write = std::find(op.writes.begin(), op.writes.end(), binding.first) != op.writes.end();
                if (!write) {
                    if (isPrivate(binding.first) && !defined.count(binding.first) && !produced.count(binding.first) && r.undefined++ == 0)
                        undefinedExample = "dispatch " + op.function + " reads private texture 0x" + hex(binding.first) + " that nothing wrote this frame";
                    continue;
                }
                note(binding.first, i);
                const auto t = textures.find(binding.first);
                if (t != textures.end() && extent(0) >= t->second.width && extent(1) >= t->second.height)
                    defined.insert(binding.first);   // a thread a texel: the dispatch covers the whole texture
            }
        }
    }
    r.privateTextures = int(produced.size());
    r.surfaceDefined = damage.empty() || draws.empty() || cover.missing(damage) == 0;
    r.path = "none";
    // A blurred texture made this frame from the desktop content: walk the frame's producers back to a source.
    const auto chain = [&](uint64_t start) {
        std::vector<uint64_t> frontier{start};
        std::set<uint64_t> seen{start};
        std::string how;
        for (int level = 0; level < 4 && !frontier.empty() && how.empty(); level++) {
            std::vector<uint64_t> next;
            for (uint64_t t : frontier) {
                for (const Op &op : ops) {
                    std::vector<uint64_t> inputs;
                    bool makes = false, compute = false;
                    if (op.kind == Kind::draw && op.target == t) makes = true, inputs = op.sampled;
                    else if (op.kind == Kind::dispatch && std::find(op.writes.begin(), op.writes.end(), t) != op.writes.end()) {
                        makes = compute = true;
                        // `writes` holds what the dispatch may write; a read-write intermediate (Core Animation's blur
                        // chain) is an input of the next stage all the same.
                        for (const auto &binding : op.bound)
                            if (binding.first != t) inputs.push_back(binding.first);
                    }
                    if (!makes) continue;
                    for (uint64_t in : inputs) {
                        const auto t2 = textures.find(in);
                        const bool source = in == gWallpaper || in == gSurface || (t2 != textures.end() && t2->second.cpuOwned);
                        if (source) how = compute ? "compute" : "fragment";
                        else if (isPrivate(in) && !seen.count(in)) { seen.insert(in); next.push_back(in); }
                    }
                }
            }
            frontier = next;
        }
        return how;
    };
    // The dock's glass: a blended draw over the dock that samples a texture this frame made before it, and that
    // texture is made (through at most four stages) from the wallpaper, the desktop or an uploaded image.
    r.glass = true;
    bool glassSeen = false;
    if (!gDock.empty() && !draws.empty()) {
        Cover glass{uint32_t(gW), uint32_t(gH)};
        bool linked = false;
        for (size_t i = 0; i < ops.size(); i++) {
            const Op &op = ops[i];
            if (op.kind != Kind::draw || !op.blend) continue;
            const Rect footprint = intersect(op.scissor, op.viewport);
            if (intersect(footprint, gDock).empty()) continue;
            bool glassTexture = false;
            for (uint64_t s : op.sampled) {
                if (!order.count(s) || order[s] >= i) continue;
                glassTexture = true;
                const std::string how = chain(s);
                if (!how.empty() && !linked) linked = true, r.glassPath = how;
            }
            if (glassTexture) glass.add(footprint), glassSeen = true;
        }
        r.glass = linked && glass.missing(gDock) == 0;
    }
    // The wallpaper where the scene shows it, and where the moved window was: painted this frame by an opaque draw
    // of the wallpaper texture.
    const auto painted = [&](double px, double py) {
        for (const Op *op : draws)
            if (op->target == gSurface && op->opaqueWrite && covers(intersect(op->scissor, op->viewport), px, py) &&
                std::find(op->sampled.begin(), op->sampled.end(), gWallpaper) != op->sampled.end()) return true;
        return false;
    };
    std::string missed;
    r.wallpaper = r.repainted = true;
    if (getenv("WSDRAG_MODEL_DEBUG") && !probes.empty())
        for (const Op *op : draws) {
            const Rect fp = intersect(op->scissor, op->viewport);
            if (covers(fp, probes[0].first, probes[0].second))
                printf("model-debug cover probe=(%g,%g) serial=%llu %s opaque=%d blend=%d wallpaper=%d sampled=%zu sc=%s\n", probes[0].first, probes[0].second,
                       (unsigned long long)op->serial, op->functions.c_str(), int(op->opaqueWrite), int(op->blend),
                       int(std::find(op->sampled.begin(), op->sampled.end(), gWallpaper) != op->sampled.end()), op->sampled.size(), text(op->scissor).c_str());
        }
    for (const auto &p : probes) {
        if (!covers(damage, p.first, p.second)) continue;     // outside what Core Animation was asked to update
        r.wallpaperProbes++;
        if (!painted(p.first, p.second))
            r.wallpaper = false, missed = "wallpaper texel (" + std::to_string(int(p.first)) + "," + std::to_string(int(p.second)) + ") has no opaque draw of the wallpaper texture";
    }
    for (const auto &p : vacated) {
        if (!covers(damage, p.first, p.second)) continue;
        r.vacatedProbes++;
        if (!painted(p.first, p.second))
            r.repainted = false, missed = "texel (" + std::to_string(int(p.first)) + "," + std::to_string(int(p.second)) + "), which the window left behind, has no opaque draw of the wallpaper texture";
    }
    if (draws.empty()) {   // an unchanged frame: Core Animation drew nothing and the surface keeps the frame before
        r.wallpaper = r.repainted = r.glass = r.surfaceDefined = true;
        r.wallpaperProbes = r.vacatedProbes = 0;
    }
    if (!r.surfaceDefined && r.first.empty()) r.first = "no opaque draw of the frame covers the updated region " + text(damage);
    if ((!r.wallpaper || !r.repainted || !r.glass) && r.first.empty())
        r.first = missed.empty() ? "a blended draw over the dock does not sample a texture its frame made from the wallpaper, the desktop or an upload" : missed;
    if (r.undefined && r.first.empty()) r.first = undefinedExample;
    // The wallpaper's texture is known once the first frame bound it: before that no content check can name it.
    r.wallpaperDrawn = !probes.empty() && gWallpaper != 0;
    r.glassDrawn = glassSeen && gWallpaper != 0;
    r.glassFrames = r.glassDrawn;
    // How the dock's backdrop was made in this frame: compute kernels when it dispatched (the backdrop capture is
    // the only compute Core Animation sends in these scenes), else its fragment blur, else nothing was drawn over it.
    r.path = !r.glassDrawn ? "none" : dispatches.size() ? "compute" : gBlurShaders ? "fragment" : "none";
    { std::lock_guard<std::mutex> lock(gLock); for (uint64_t address : producedEver) gProducedEver.insert(address); }
    return r;
}
} // namespace om
