/* SPDX-License-Identifier: MIT */
// The oracle of gl_mixed.inc: a reader of the recorded packets and a model of the output merger. Register
// addresses and fields are those of Mesa's a6xx.xml (A8XX variants), written out here so that the driver's own
// packers cannot be wrong on both sides.
namespace glMixed {

using Grid = std::array<uint32_t, kSide * kSide>;

// 16 rows from the surface's first; the letters are palette().
constexpr const char* kMixed[kSide] = {
    "rrrrrrrrmmmmmmmm", "rrrrrrrrmmmmmmmm", "rrrryyyyyyyymmmm", "rrrryyyyyyyymmmm",
    "rrrryyyyyyyybbbb", "kkkkggggggggdddd", "kkkkggggggggdddd", "kkkkggggggggdddd",
    "ccccggggggggdddd", "ccccggggggggdddd", "ccccccccdddddddd", "wwwwwwwwbbbbbbbb",
    "wwwwwwwwbbbbkkkk", "wwwwwwwwbbbbkkkk", "wwwwwwwwbbbbkkkk", "wwwwwwwwbbbbkkkk",
};
uint32_t palette(char letter)
{
    switch (letter) {
    case 'r': return 0xffff0000; // red
    case 'm': return 0x00ff00ff; // Metal's green, inverted
    case 'y': return 0xffffff00; // yellow, where the clear let it through
    case 'b': return 0x00ffff00; // Metal's blue, inverted
    case 'k': return 0xff000000; // black: red and cyan, or Metal's last draw
    case 'g': return 0xff00ff00; // yellow and cyan
    case 'd': return 0x0000ff00; // inverted blue and cyan
    case 'c': return 0xff00ffff; // white and cyan
    case 'w': return 0xffffffff; // white
    }
    throw std::runtime_error("gl-mixed: a letter without a colour");
}

Grid expected()
{
    Grid grid;
    for (unsigned i = 0; i < grid.size(); ++i)
        grid[i] = palette(kMixed[i / kSide][i % kSide]);
    return grid;
}

unsigned differing(const Grid& a, const Grid& b)
{
    unsigned count = 0;
    for (unsigned i = 0; i < a.size(); ++i)
        count += a[i] != b[i];
    return count;
}

void show(const char* title, const Grid& grid)
{
    printf("%s\n", title);
    for (unsigned y = 0; y < kSide; ++y) {
        for (unsigned x = 0; x < kSide; ++x)
            printf("%08x ", grid[y * kSide + x]);
        printf("\n");
    }
}

// The Mac's own answer.
void measure(id<MTLDevice> device)
{
    std::vector<Op> ops;
    script = &ops;
    IOSurfaceRef surface = makeSurface();
    {
        Metal metal(device);
        GL gl;
        shared(metal, gl, surface);
    }
    Grid grid;
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
    for (unsigned y = 0; y < kSide; ++y)
        std::memcpy(&grid[y * kSide],
                    static_cast<const char*>(IOSurfaceGetBaseAddress(surface)) + y * IOSurfaceGetBytesPerRow(surface),
                    kSide * 4);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    CFRelease(surface);
    const unsigned wrong = differing(grid, expected());
    if (wrong)
        show("this Mac drew", grid);
    printf("gl-mixed on %s: %u of %zu pixels differ from the expected ones\n", device.name.UTF8String, wrong, grid.size());
    require(!wrong, "gl-mixed: this Mac does not draw the expected pixels");
}

// ---- The recorded stream ------------------------------------------------------------------------------------

struct Record {
    DMTrace meta{};
    DMTracePayload payload{};
    std::vector<uint32_t> words;
};

std::vector<Record> records(size_t from)
{
    const auto read = symbol<decltype(&::dmTrace)>("dmTrace");
    std::vector<Record> all;
    for (size_t index = from;; ++index) {
        Record record;
        const size_t bytes = read(index, &record.meta, nullptr, 0);
        if (!bytes)
            return all;
        std::vector<char> data(bytes);
        read(index, nullptr, data.data(), bytes);
        std::memcpy(&record.payload, data.data(), sizeof record.payload);
        if (record.meta.kind == uint32_t(DMTraceKind::ib)) {
            record.words.resize((bytes - sizeof record.payload) / 4);
            std::memcpy(record.words.data(), data.data() + sizeof record.payload, record.words.size() * 4);
        }
        all.push_back(std::move(record));
    }
}

size_t recorded()
{
    const auto read = symbol<decltype(&::dmTrace)>("dmTrace");
    size_t count = 0;
    DMTrace meta;
    while (read(count, &meta, nullptr, 0))
        ++count;
    return count;
}

using Registers = std::map<uint32_t, uint32_t>;
struct Draw {
    Registers at;
    uint32_t initiator = 0, vertices = 0;
    uint32_t reg(uint32_t address) const
    {
        const auto found = at.find(address);
        if (found == at.end()) {
            char text[80];
            snprintf(text, sizeof text, "gl-mixed: register 0x%04x is not programmed at a draw", address);
            throw std::runtime_error(text);
        }
        return found->second;
    }
};

// Primaries in submission order; an indirect buffer runs where the packet calls it.
struct Walk {
    std::vector<Record> all;
    size_t from;
    Registers now;
    std::vector<Draw> draws;

    void run(size_t index)
    {
        const auto& words = all[index].words;
        for (size_t i = 0; i < words.size();) {
            const uint32_t header = words[i];
            if (header >> 28 == 4) {
                const uint32_t count = header & 0x7f, address = header >> 8 & 0x3ffff;
                for (uint32_t k = 0; k < count; ++k)
                    now[address + k] = words.at(i + 1 + k);
                i += 1 + count;
                continue;
            }
            require(header >> 28 == 7, "gl-mixed: not a packet");
            const uint32_t opcode = header >> 16 & 0x7f, count = header & 0x3fff;
            if (opcode == 0x3f || opcode == 0x37) { // CP_INDIRECT_BUFFER, _PFD
                const uint64_t address = words.at(i + 1) | uint64_t(words.at(i + 2)) << 32;
                for (size_t child = 0; child < all.size(); ++child)
                    if (all[child].meta.kind == uint32_t(DMTraceKind::ib) && all[child].payload.parent == from + index + 1 &&
                        all[child].payload.iova == address && all[child].payload.parentOffset / 4 >= i &&
                        all[child].payload.parentOffset / 4 <= i + count) {
                        run(child);
                        break;
                    }
            } else if (opcode == 0x38) { // CP_DRAW_INDX_OFFSET
                draws.push_back({now, words.at(i + 1), words.at(i + 3)});
            }
            i += 1 + count;
        }
    }

    explicit Walk(size_t start) : all(records(start)), from(start)
    {
        for (size_t i = 0; i < all.size(); ++i) {
            if (all[i].meta.kind != uint32_t(DMTraceKind::ib))
                continue;
            const uint64_t parent = all[i].payload.parent;
            const bool called = parent > from && all[parent - 1 - from].meta.kind == uint32_t(DMTraceKind::ib);
            if (!called)
                run(i);
        }
    }
};

// ---- The output merger --------------------------------------------------------------------------------------

struct Pixel {
    uint32_t color;
    float depth = 1;
    uint8_t stencil = 0;
};
using Surface = std::array<Pixel, kSide * kSide>;

template<class T> bool compare(uint32_t func, T a, T b) // adreno_compare_func, the new value first
{
    const bool results[] = {false, a < b, a == b, a <= b, a > b, a != b, a >= b, true};
    return results[func & 7];
}

uint8_t stencilOp(uint32_t code, uint8_t old, uint8_t reference) // adreno_stencil_op
{
    switch (code & 7) {
    case 0: return old;
    case 1: return 0;
    case 2: return reference;
    case 3: return old == 255 ? 255 : old + 1;
    case 4: return old ? old - 1 : 0;
    case 5: return uint8_t(~old);
    case 6: return uint8_t(old + 1);
    default: return uint8_t(old - 1);
    }
}

// a3xx_rop_code is the truth table of the operation: bit (2 * source + destination).
uint32_t rop(uint32_t code, uint32_t source, uint32_t destination)
{
    uint32_t out = 0;
    for (unsigned bit = 0; bit < 32; ++bit)
        out |= (code >> ((source >> bit & 1) * 2 + (destination >> bit & 1)) & 1) << bit;
    return out;
}

void apply(const Draw& draw, const Op& geometry, Surface& surface)
{
    const uint32_t topLeft = draw.reg(0x8240), bottomRight = draw.reg(0x8241); // GRAS_SC_SCREEN_SCISSOR[0]
    const uint32_t viewTopLeft = draw.reg(0x8270), viewBottomRight = draw.reg(0x8271); // GRAS_SC_VIEWPORT_SCISSOR[0]
    const uint32_t depth = draw.reg(0x8871), stencil = draw.reg(0x8880);
    const uint32_t mrt = draw.reg(0x8820);
    const uint8_t reference = uint8_t(draw.reg(0x8887));
    const float z = std::bit_cast<float>(draw.reg(0x82d4)) + // GRAS_CL_VIEWPORT[0].ZOFFSET, ZSCALE
                    std::bit_cast<float>(draw.reg(0x82d5)) * geometry.depth;
    for (unsigned y = 0; y < kSide; ++y)
        for (unsigned x = 0; x < kSide; ++x) {
            const auto within = [&](uint32_t from, uint32_t to) {
                return x >= (from & 0xffff) && x <= (to & 0xffff) && y >= from >> 16 && y <= to >> 16;
            };
            if (!within(topLeft, bottomRight) || !within(viewTopLeft, viewBottomRight))
                continue;
            Pixel& pixel = surface[y * kSide + x];
            if (stencil & 1) {
                const uint8_t read = uint8_t(draw.reg(0x8888)), write = uint8_t(draw.reg(0x8889));
                const auto store = [&](uint32_t code) {
                    pixel.stencil = uint8_t((pixel.stencil & ~write) | (stencilOp(code, pixel.stencil, reference) & write));
                };
                if (!compare<uint8_t>(stencil >> 8, reference & read, pixel.stencil & read)) {
                    store(stencil >> 11);
                    continue;
                }
                if ((depth & 1) && !compare(depth >> 2, z, pixel.depth)) {
                    store(stencil >> 17);
                    continue;
                }
                store(stencil >> 14);
            } else if ((depth & 1) && !compare(depth >> 2, z, pixel.depth)) {
                continue;
            }
            if ((depth & 3) == 3)
                pixel.depth = z;
            require(!(mrt & 3), "gl-mixed: a draw of the script blends");
            uint32_t mask = 0; // COMPONENT_ENABLE is RGBA; the surface is BGRA
            for (const auto& [enable, bits] : {std::pair{7, 0xff0000u}, {8, 0xff00u}, {9, 0xffu}, {10, 0xff000000u}})
                mask |= mrt >> enable & 1 ? bits : 0;
            const uint32_t color = mrt & 4 ? rop(mrt >> 3 & 15, geometry.color, pixel.color) : geometry.color;
            pixel.color = (pixel.color & ~mask) | (color & mask);
        }
}

Grid replayed(const std::vector<Draw>& draws, const std::vector<Op>& ops)
{
    Surface surface;
    surface.fill({0xff0000ff}); // the first Metal pass clears to blue
    for (size_t i = 0; i < draws.size(); ++i)
        apply(draws[i], ops[i], surface);
    Grid grid;
    for (unsigned i = 0; i < grid.size(); ++i)
        grid[i] = surface[i].color;
    return grid;
}

using SetVertexBytes = void (*)(id, SEL, const void*, NSUInteger, NSUInteger);
SetVertexBytes originalSetVertexBytes = nullptr;
void setVertexBytes(id encoder, SEL selector, const void* bytes, NSUInteger length, NSUInteger index)
{
    if (length >= 12)
        clearDepth = static_cast<const float*>(bytes)[2];
    originalSetVertexBytes(encoder, selector, bytes, length, index);
}

void check(bool good, const char* what, unsigned& failures)
{
    printf("%s %s\n", good ? "ok  " : "FAIL", what);
    failures += !good;
}

unsigned replay(id<MTLDevice> device)
{
    // One pass of the target per draw: the pixels do not depend on the tiles, and every draw is recorded once.
    setenv("PIANO_DIRECT_RENDER_MODE", "sysmem", 1);
    const auto hand = symbol<decltype(&::piano_phase3_host_gl_device)>("piano_phase3_host_gl_device");
    const auto handed = symbol<decltype(&::piano_phase3_host_gl_device_handed)>("piano_phase3_host_gl_device_handed");
    hand((__bridge void*)device);
    setenv("GLR_OVERRIDE_MTL_INDEX", "0", 1);
    unsigned failures = 0;
    std::vector<Op> ops;
    script = &ops;
    Metal metal(device);
    GL gl;
    require(handed() > 0, "gl-mixed: the renderer did not take the Direct device");

    // The renderer's encoders are the device's own: its clear passes the depth through this call.
    Method bytes = nullptr;
    {
        id<MTLCommandBuffer> other = [metal.queue commandBuffer];
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.renderTargetWidth = pass.renderTargetHeight = kSide;
        pass.defaultRasterSampleCount = 1;
        id<MTLRenderCommandEncoder> encoder = [other renderCommandEncoderWithDescriptor:pass];
        bytes = class_getInstanceMethod(object_getClass(encoder), @selector(setVertexBytes:length:atIndex:));
        [encoder endEncoding];
    }
    require(bytes != nullptr, "gl-mixed: the encoder has no setVertexBytes:length:atIndex:");
    originalSetVertexBytes = (SetVertexBytes)method_setImplementation(bytes, (IMP)setVertexBytes);

    // 1. The shared surface.
    IOSurfaceRef surface = makeSurface();
    size_t start = recorded();
    shared(metal, gl, surface);
    CFRelease(surface);
    method_setImplementation(bytes, (IMP)originalSetVertexBytes);
    const Walk frame(start);
    check(frame.draws.size() == ops.size(), "every draw and clear of the script is one draw of the stream", failures);
    for (size_t i = 0; i < frame.draws.size() && i < ops.size(); ++i)
        printf("     %-22s rop %02x depth %03x stencil %05x ref %04x scissor %08x-%08x target %08x\n", ops[i].name,
               frame.draws[i].reg(0x8820), frame.draws[i].reg(0x8871), frame.draws[i].reg(0x8880), frame.draws[i].reg(0x8887),
               frame.draws[i].reg(0x8240), frame.draws[i].reg(0x8241), frame.draws[i].reg(0x8825));
    if (frame.draws.size() == ops.size()) {
        bool one = true, kept = true;
        for (const auto& draw : frame.draws)
            one &= draw.reg(0x8825) == frame.draws[0].reg(0x8825) && draw.reg(0x8826) == frame.draws[0].reg(0x8826); // RB_MRT_BASE
        for (size_t i = 1; i + 1 < frame.draws.size(); ++i) // OpenGL's: RB_DEPTH_BUFFER_BASE, RB_STENCIL_BUFFER_BASE
            for (const uint32_t base : {0x8875u, 0x8876u, 0x8884u, 0x8885u})
                kept &= frame.draws[i].reg(base) == frame.draws[1].reg(base);
        check(one, "Metal's and OpenGL's draws reach one surface", failures);
        check(kept, "both OpenGL passes keep one depth and stencil", failures);
        const Grid want = expected(), got = replayed(frame.draws, ops);
        const unsigned wrong = differing(got, want);
        if (wrong)
            show("the stream draws", got);
        printf("     %u of %zu pixels differ from the Mac's\n", wrong, got.size());
        check(!wrong, "the stream draws the Mac's pixels", failures);
        // The oracle has to notice each part it is there for.
        unsigned blind = 0;
        const auto control = [&](const char* what, auto change) {
            auto draws = frame.draws;
            auto changed = ops;
            change(draws, changed);
            if (!differing(replayed(draws, changed), want)) {
                printf("     not noticed: %s\n", what);
                ++blind;
            }
        };
        for (size_t i = 0; i < ops.size(); ++i)
            control(ops[i].name, [&](auto& draws, auto& changed) {
                draws.erase(draws.begin() + long(i));
                changed.erase(changed.begin() + long(i));
            });
        for (size_t i = 0; i < ops.size(); ++i) {
            if (ops[i].clear) {
                if (i == 3)
                    control("a clear to another depth", [&](auto&, auto& changed) { changed[i].depth = 0.4f; });
                control("a clear without its scissor", [&](auto& draws, auto&) {
                    draws[i].at[0x8240] = 0;
                    draws[i].at[0x8241] = (kSide - 1) << 16 | (kSide - 1);
                });
            }
            if (frame.draws[i].reg(0x8820) & 4)
                control("no logic operation", [&](auto& draws, auto&) { draws[i].at[0x8820] &= ~4u; });
        }
        control("two draws exchanged", [&](auto& draws, auto& changed) {
            std::swap(draws[3], draws[4]);
            std::swap(changed[3], changed[4]);
        });
        check(!blind, "the oracle notices a lost draw or clear, a wide clear, a lost operation and a wrong order", failures);
    }

    // 2. State no pixel of the shared surface shows.
    ops.clear();
    start = recorded();
    gl.states();
    const Walk states(start);
    check(states.draws.size() == 5, "five draws with line width and sample coverage", failures);
    if (states.draws.size() == 5) {
        const auto halfWidth = [&](size_t i) { return states.draws[i].reg(0x8209) >> 3 & 0xff; }; // GRAS_SU_CNTL, quarter pixels
        const auto samples = [&](size_t i) { return states.draws[i].reg(0x8865) >> 16 & 15; };    // RB_BLEND_CNTL
        printf("     half widths %u %u, sample masks %x %x %x\n", halfWidth(0), halfWidth(1), samples(2), samples(3), samples(4));
        check(halfWidth(0) == 2 && halfWidth(1) == 10, "glLineWidth(1) and (5) are lines of 1 and 5 pixels", failures);
        check(samples(2) == 0x3, "glSampleCoverage(0.5) covers two of four samples", failures);
        check(samples(3) == 0xe, "glSampleCoverage(0.25, inverted) covers the other three", failures);
        check(samples(4) == 0xf, "without GL_SAMPLE_COVERAGE all four", failures);
    }

    // 3. The words the renderer has for a window (its origin is the lower edge) and for a pass that draws nothing.
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:kSide height:kSide
                                                                mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    uint32_t modes[2] = {};
    for (unsigned lower = 0; lower < 2; ++lower) {
        id<MTLRenderPipelineState> sprite = metal.pipeline("p", "s", ^(MTLRenderPipelineDescriptor* pipeline) {
          pipeline.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
          ((void (*)(id, SEL, BOOL))objc_msgSend)(pipeline, sel_registerName("setPointCoordLowerLeft:"), lower);
        });
        start = recorded();
        metal.pass(target, MTLLoadActionClear, ^(id<MTLRenderCommandEncoder> encoder) {
          [encoder setRenderPipelineState:sprite];
          [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
        });
        const Walk points(start);
        require(points.draws.size() == 1, "gl-mixed: a point is one draw");
        modes[lower] = points.draws[0].reg(0x9248); // VPC_VARYING_REPLACE_MODE[0]
    }
    printf("     replace modes %08x %08x\n", modes[0], modes[1]);
    // a6xx_varying_ps_repl_mode, two bits a component: S = 1, T = 2, 1 - T = 3.
    check((modes[0] & 15) == 0x9 && (modes[1] & 15) == 0xd, "a point's coordinates count from the edge the pipeline names", failures);

    NSError* error = nil;
    auto* silent = [MTLRenderPipelineDescriptor new];
    silent.vertexFunction = [metal.library newFunctionWithName:@"w"];
    silent.rasterizationEnabled = NO;
    silent.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> vertexOnly = [device newRenderPipelineStateWithDescriptor:silent error:&error];
    check(vertexOnly != nil, "a pipeline may rasterize nothing", failures);
    if (!vertexOnly)
        printf("     %s\n", error.localizedDescription.UTF8String ?: "");
    else {
        id<MTLBuffer> out = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
        start = recorded();
        metal.pass(target, MTLLoadActionLoad, ^(id<MTLRenderCommandEncoder> encoder) {
          [encoder setRenderPipelineState:vertexOnly];
          [encoder setVertexBuffer:out offset:0 atIndex:0];
          [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        });
        const Walk nothing(start);
        check(nothing.draws.size() == 1 && (nothing.draws[0].reg(0x930d) & 4), "its draw runs with the rasterizer off", failures);
    }
    script = nullptr;
    printf("gl-mixed: %u failure(s)\n", failures);
    return failures;
}

} // namespace glMixed
