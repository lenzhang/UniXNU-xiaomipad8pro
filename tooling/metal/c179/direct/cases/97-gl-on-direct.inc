/* SPDX-License-Identifier: MIT */

// OpenGL on the Direct device.
//   A. The two encoder answers OpenGL's renderer needs for GL's raster rules, read from the draw IB (dm-40's
//      reader): an indexed strip restarts by default and takes the first vertex as the provoking one (PC_CNTL
//      1; a list does not restart by default, dm-40); setProvokingVertexMode:Last adds PROVOKING_VTX_LAST;
//      setPrimitiveRestartEnabled:index: turns
//      restart off for that index type only, setPrimitiveRestartEnabled: for both. The renderer skips a
//      selector that is not really there (it asks objc_opt_respondsToSelector), so they must be methods.
//   B. End to end: Apple's own OpenGL renderer of this Mac, in this process, handed the Direct device under
//      test by MTLCopyAllDevices (the host transport's GL hand-off), draws offscreen frames. Before the GL
//      shader records were translated (DirectGLCoreIR.inc) they came back from Apple's _MTLDevice as foreign
//      functions and every pipeline was refused; its reflection requests then ended the process, and so did
//      glGenerateMipmap while canGenerateMipmapLevels answered yes (the renderer asserts on that path).
#define GL_SILENCE_DEPRECATION 1
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl.h>
// libobjc's own, which the renderer asks: a method of the class, not a forwarded selector.
extern "C" BOOL objc_opt_respondsToSelector(id object, SEL selector);

namespace dm97Fixture {

GLuint shader(GLenum kind, const char* text)
{
    GLuint object = glCreateShader(kind);
    glShaderSource(object, 1, &text, nullptr);
    glCompileShader(object);
    GLint ok = 0;
    glGetShaderiv(object, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        GLsizei length = 0;
        glGetShaderInfoLog(object, sizeof log, &length, log);
        require(false, log);
    }
    return object;
}

GLuint program()
{
    static const char* vertex = "#version 120\n"
        "attribute vec3 position; attribute vec4 colour; uniform mat4 mvp; varying vec4 vcolour;\n"
        "void main(){ gl_Position = mvp * vec4(position, 1.0); vcolour = colour; }\n";
    static const char* fragment = "#version 120\n"
        "uniform sampler2D tex; uniform vec4 tint; varying vec4 vcolour;\n"
        "void main(){ gl_FragColor = texture2D(tex, vcolour.xy) * vcolour * tint; }\n";
    GLuint linked = glCreateProgram();
    glAttachShader(linked, shader(GL_VERTEX_SHADER, vertex));
    glAttachShader(linked, shader(GL_FRAGMENT_SHADER, fragment));
    glLinkProgram(linked);
    GLint ok = 0;
    glGetProgramiv(linked, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096];
        GLsizei length = 0;
        glGetProgramInfoLog(linked, sizeof log, &length, log);
        require(false, log);
    }
    return linked;
}

bool reallyResponds(id object, SEL selector)
{
    // The renderer's own test (gldMTLRespondsToSelector): a method of the class, not a forwarded selector.
    return class_getInstanceMethod(object_getClass(object), selector) != nullptr &&
           objc_opt_respondsToSelector(object, selector);
}

void requirePcCntl(const std::vector<dm40Fixture::DrawSnapshot>& draws, uint32_t expected, const char* what)
{
    require(!draws.empty(), what);
    for (const auto& draw : draws)
        require(draw.indexed && draw.has_pc && draw.has_vpc && draw.pc_cntl == expected &&
                    draw.vpc_pc_cntl == expected, what);
}

} // namespace dm97Fixture

#include "../tests/bundle_gl_frames.inc"

static void dm97(id<MTLDevice> device, char** argv)
{
    using namespace dm97Fixture;
    const SEL restartAt = sel_registerName("setPrimitiveRestartEnabled:index:");
    const SEL provoking = sel_registerName("setProvokingVertexMode:");
    {
        using namespace dm40Fixture;
        auto shaders = library(device, argv[2]);
        auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
        auto queue = [device newCommandQueue];
        require(pipeline && queue, "dm97 pipeline/queue creation");
        auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                             width:64 height:64 mipmapped:NO];
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:descriptor];
        auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
        const std::array<uint16_t, 3> indices16{0, 1, 2};
        const std::array<uint32_t, 3> indices32{0, 1, 2};
        auto index16 = [device newBufferWithBytes:indices16.data() length:sizeof(indices16) options:shared];
        auto index32 = [device newBufferWithBytes:indices32.data() length:sizeof(indices32) options:shared];
        require(target && vertex && index16 && index32, "dm97 buffers");
        auto makePass = [&] {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            return pass;
        };
        // One command buffer per step: every encoder starts from Metal's defaults.
        auto draw = [&](MTLIndexType type, void (^configure)(id<MTLRenderCommandEncoder>)) {
            const size_t start = dm05Fixture::readTrace().size();
            @autoreleasepool {
                auto* buffer = [queue commandBuffer];
                auto* encoder = [buffer renderCommandEncoderWithDescriptor:makePass()];
                [encoder setRenderPipelineState:pipeline];
                [encoder setVertexBuffer:vertex offset:0 atIndex:0];
                if (configure)
                    configure(encoder);
                [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:3 indexType:type
                                  indexBuffer:type == MTLIndexTypeUInt16 ? index16 : index32 indexBufferOffset:0];
                [encoder endEncoding];
                finish(buffer);
            }
            return collectDrawsSince(start);
        };
        requirePcCntl(draw(MTLIndexTypeUInt16, nil), 1u,
                      "dm97 an indexed strip must restart and take the first vertex as the provoking one by default");
        requirePcCntl(draw(MTLIndexTypeUInt16, ^(id<MTLRenderCommandEncoder> encoder) {
            ((void (*)(id, SEL, NSUInteger))objc_msgSend)(encoder, provoking, NSUInteger(1)); // last
        }), 3u, "dm97 setProvokingVertexMode:Last did not reach PC_CNTL.PROVOKING_VTX_LAST");
        auto noRestart16 = ^(id<MTLRenderCommandEncoder> encoder) {
            ((void (*)(id, SEL, BOOL, NSUInteger))objc_msgSend)(encoder, restartAt, NO, MTLIndexTypeUInt16);
        };
        // A new encoder starts from the defaults again (first vertex provoking: no bit 1).
        requirePcCntl(draw(MTLIndexTypeUInt16, noRestart16), 0u,
                      "dm97 setPrimitiveRestartEnabled:NO atIndex:UInt16 did not turn restart off for 16-bit indices");
        requirePcCntl(draw(MTLIndexTypeUInt32, noRestart16), 1u,
                      "dm97 setPrimitiveRestartEnabled:NO atIndex:UInt16 turned restart off for 32-bit indices too");
        const SEL restart = sel_registerName("setPrimitiveRestartEnabled:");
        requirePcCntl(draw(MTLIndexTypeUInt32, ^(id<MTLRenderCommandEncoder> encoder) {
            ((void (*)(id, SEL, BOOL))objc_msgSend)(encoder, restart, NO);
        }), 0u, "dm97 setPrimitiveRestartEnabled:NO did not turn restart off for 32-bit indices");

        // State belongs to the draw recorded before a change, not to the encoder's final state at execution.
        // Indexed and non-indexed draws cover provoking vertex; the indexed pair also covers primitive restart.
        {
            const size_t start = dm05Fixture::readTrace().size();
            @autoreleasepool {
                auto* buffer = [queue commandBuffer];
                auto* encoder = [buffer renderCommandEncoderWithDescriptor:makePass()];
                [encoder setRenderPipelineState:pipeline];
                [encoder setVertexBuffer:vertex offset:0 atIndex:0];
                [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:3 indexType:MTLIndexTypeUInt16
                                  indexBuffer:index16 indexBufferOffset:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                ((void (*)(id, SEL, NSUInteger))objc_msgSend)(encoder, provoking, NSUInteger(1));
                ((void (*)(id, SEL, BOOL, NSUInteger))objc_msgSend)(encoder, restartAt, NO, MTLIndexTypeUInt16);
                [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:3 indexType:MTLIndexTypeUInt16
                                  indexBuffer:index16 indexBufferOffset:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encoder endEncoding];
                finish(buffer);
            }
            const auto draws = collectDrawsSince(start);
            require(draws.size() >= 4 && draws.size() % 4 == 0,
                    "dm97 state-sequence pass did not emit groups of four draws");
            const std::array<uint32_t, 4> expected{1u, 0u, 2u, 2u};
            for (size_t i = 0; i < draws.size(); i += 4)
                for (size_t j = 0; j < 4; ++j)
                    require(draws[i + j].pc_cntl == expected[j] && draws[i + j].vpc_pc_cntl == expected[j],
                            "dm97 a later provoking/restart change moved an earlier draw's raster state");
        }
        @autoreleasepool {
            auto* encoder = [[queue commandBuffer] renderCommandEncoderWithDescriptor:makePass()];
            require(reallyResponds(encoder, restartAt) && reallyResponds(encoder, provoking) &&
                        reallyResponds(encoder, restart),
                    "dm97 the restart and provoking-vertex selectors are not methods of the render encoder");
            [encoder endEncoding];
        }
        // OpenGL's renderer ends command buffers with commitAndHold: Metal's commit with wakeOnCommit cleared
        // (Metal 0x1942c6b3c). Forwarded, nothing in them was committed.
        @autoreleasepool {
            auto* buffer = [queue commandBuffer];
            require(reallyResponds(buffer, sel_registerName("commitAndHold")),
                    "dm97 commitAndHold is not a method of the command buffer");
            ((void (*)(id, SEL))objc_msgSend)(buffer, sel_registerName("commitAndHold"));
            [buffer waitUntilCompleted];
            require(buffer.status == MTLCommandBufferStatusCompleted, "dm97 commitAndHold did not commit its command buffer");
        }
        puts("dm97 encoder: indexed draws restart by default; provoking vertex and restart per index type are settable; "
             "commitAndHold commits");
    }
    dm97GLFrames(device);
}
