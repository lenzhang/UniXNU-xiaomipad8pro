/* SPDX-License-Identifier: MIT */
// OpenGL and Metal draw one surface, and OpenGL clears depth and stencil in the middle of its drawing.
//
// The script below runs twice. On a Mac's own GPU (gl_mixed.mm --apple) it gives the pixels kMixed: measured, not
// derived from this driver. On the Direct device the simulated kernel runs no shaders, so the oracle replays the
// recorded command stream: it walks the packets in the order the CP does, and for every draw applies what the
// stream programmed (scissor, depth, stencil, write mask, logic operation, target) to a surface of its own. Only a
// draw's geometry, depth and colour come from the script. The end result has to be the Mac's.
//
// Before this change the Direct device ignored the renderer's logic operation, sample coverage, point origin and
// line width: the draws reached the GPU as plain ones.
#define GL_SILENCE_DEPRECATION 1
#import <OpenGL/OpenGL.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/gl.h>
#import <OpenGL/glext.h>

namespace glMixed {

constexpr unsigned kSide = 16;
constexpr float kLayers[] = {-0.6f, -0.4f, 0.0f, 0.2f}; // window depths 0.2, 0.3, 0.5, 0.6

// What the script draws, in order; a clear inside a pass is a draw of the renderer's own.
struct Op {
    const char* name;
    bool clear = false;
    uint32_t color = 0; // BGRA8, as the surface holds it
    float depth = 0;    // the vertices' z in clip space; the stream's viewport makes it a window depth
};
std::vector<Op>* script = nullptr;
void op(Op next) { script->push_back(next); }
// The z of the last clear the renderer drew: a vertex constant, which no register holds (gl_mixed_oracle.inc sets it).
float clearDepth = 0;
void clear(const char* name, GLbitfield planes)
{
    op({name, true});
    glClear(planes);
    script->back().depth = clearDepth;
}

const char* const kMetalSource =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
    "struct Point { float4 at [[position]]; float size [[point_size]]; };\n"
    "vertex Point p() { return {float4(0, 0, 0, 1), 8}; }\n"
    "vertex void w(uint i [[vertex_id]], device uint* out [[buffer(0)]]) { out[i] = i + 1; }\n"
    "fragment float4 f(constant float4& c [[buffer(0)]]) { return c; }\n"
    "fragment float4 s(float2 at [[point_coord]]) { return float4(at, 0, 1); }\n";

struct Metal {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLLibrary> library;
    id<MTLRenderPipelineState> flat;

    explicit Metal(id<MTLDevice> on) : device(on), queue([on newCommandQueue])
    {
        NSError* error = nil;
        library = [device newLibraryWithSource:@(kMetalSource) options:nil error:&error];
        require(library != nil, error.localizedDescription.UTF8String ?: "gl-mixed: no Metal library");
        flat = pipeline("v", "f", nullptr);
    }

    id<MTLRenderPipelineState> pipeline(const char* vertex, const char* fragment,
                                        void (^edit)(MTLRenderPipelineDescriptor*))
    {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@(vertex)];
        desc.fragmentFunction = fragment ? [library newFunctionWithName:@(fragment)] : nil;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        if (edit)
            edit(desc);
        NSError* error = nil;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(state != nil, error.localizedDescription.UTF8String ?: "gl-mixed: no Metal pipeline");
        return state;
    }

    void pass(id<MTLTexture> target, MTLLoadAction load, void (^draw)(id<MTLRenderCommandEncoder>))
    {
        auto* desc = [MTLRenderPassDescriptor renderPassDescriptor];
        desc.colorAttachments[0].texture = target;
        desc.colorAttachments[0].loadAction = load;
        desc.colorAttachments[0].storeAction = MTLStoreActionStore;
        desc.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:desc];
        draw(encoder);
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted, "gl-mixed: a Metal pass did not complete");
    }

    void fill(id<MTLTexture> target, MTLLoadAction load, MTLScissorRect rect, std::array<float, 4> rgba,
              uint32_t color, const char* name)
    {
        pass(target, load, ^(id<MTLRenderCommandEncoder> encoder) {
          [encoder setRenderPipelineState:flat];
          [encoder setScissorRect:rect];
          [encoder setFragmentBytes:rgba.data() length:sizeof rgba atIndex:0];
          op({name, false, color, 0});
          [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
    }

    id<MTLTexture> view(IOSurfaceRef surface)
    {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:kSide height:kSide mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        require(texture != nil, "gl-mixed: no Metal texture of the surface");
        return texture;
    }
};

struct GL {
    CGLContextObj context = nullptr;
    GLuint flat = 0, sprite = 0, vertices = 0;
    GLint tint = -1;

    static GLuint shader(GLenum kind, const char* text)
    {
        const GLuint made = glCreateShader(kind);
        glShaderSource(made, 1, &text, nullptr);
        glCompileShader(made);
        GLint good = 0;
        glGetShaderiv(made, GL_COMPILE_STATUS, &good);
        require(good, "gl-mixed: a GLSL shader did not compile");
        return made;
    }

    GL()
    {
        const CGLPixelFormatAttribute attributes[] = {kCGLPFAAccelerated, kCGLPFANoRecovery, kCGLPFAColorSize,
                                                      (CGLPixelFormatAttribute)24, (CGLPixelFormatAttribute)0};
        CGLPixelFormatObj format = nullptr;
        GLint count = 0;
        require(CGLChoosePixelFormat(attributes, &format, &count) == kCGLNoError && count > 0, "gl-mixed: pixel format");
        require(CGLCreateContext(format, nullptr, &context) == kCGLNoError && context, "gl-mixed: context");
        CGLDestroyPixelFormat(format);
        CGLSetCurrentContext(context);
        flat = glCreateProgram();
        glAttachShader(flat, shader(GL_VERTEX_SHADER, "#version 120\nattribute vec3 position;\n"
                                                      "void main() { gl_Position = vec4(position, 1.0); }\n"));
        glAttachShader(flat, shader(GL_FRAGMENT_SHADER, "#version 120\nuniform vec4 tint;\n"
                                                        "void main() { gl_FragColor = tint; }\n"));
        glBindAttribLocation(flat, 0, "position");
        glLinkProgram(flat);
        glUseProgram(flat);
        tint = glGetUniformLocation(flat, "tint");
        // One triangle over the whole target per layer.
        std::vector<float> data;
        for (const float z : kLayers)
            for (const auto& at : {std::array{-1.f, -1.f}, std::array{3.f, -1.f}, std::array{-1.f, 3.f}})
                data.insert(data.end(), {at[0], at[1], z});
        glGenBuffers(1, &vertices);
        glBindBuffer(GL_ARRAY_BUFFER, vertices);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(data.size() * sizeof(float)), data.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    }

    void draw(const char* name, unsigned layer, std::array<GLfloat, 4> rgba, GLenum mode = GL_TRIANGLES)
    {
        const auto byte = [](float channel) { return uint32_t(channel * 255.0f + 0.5f); };
        op({name, false, byte(rgba[3]) << 24 | byte(rgba[0]) << 16 | byte(rgba[1]) << 8 | byte(rgba[2]), kLayers[layer]});
        glUniform4fv(tint, 1, rgba.data());
        glDrawArrays(mode, GLint(layer * 3), mode == GL_LINES ? 2 : 3);
    }

    // The frame that shares the surface with Metal.
    void frame(IOSurfaceRef surface)
    {
        GLuint color = 0, depth = 0, framebuffer = 0;
        glGenTextures(1, &color);
        glBindTexture(GL_TEXTURE_RECTANGLE_ARB, color);
        require(CGLTexImageIOSurface2D(context, GL_TEXTURE_RECTANGLE_ARB, GL_RGBA, kSide, kSide, GL_BGRA,
                                       GL_UNSIGNED_INT_8_8_8_8_REV, surface, 0) == kCGLNoError,
                "gl-mixed: no GL texture of the surface");
        glGenRenderbuffersEXT(1, &depth);
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, depth);
        glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_DEPTH24_STENCIL8_EXT, kSide, kSide);
        glGenFramebuffersEXT(1, &framebuffer);
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffer);
        glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_RECTANGLE_ARB, color, 0);
        for (const GLenum at : {GL_DEPTH_ATTACHMENT_EXT, GL_STENCIL_ATTACHMENT_EXT})
            glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, at, GL_RENDERBUFFER_EXT, depth);
        require(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT, "gl-mixed: framebuffer");
        glViewport(0, 0, kSide, kSide);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glEnable(GL_STENCIL_TEST);

        // The first pass leaves depth 0.3 and stencil 1 in the left half; Metal's pixels stay elsewhere.
        glClearDepth(1);
        glClearStencil(0);
        glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, 8, 16);
        glStencilFunc(GL_ALWAYS, 1, 0xff);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        draw("left half", 1, {1, 0, 0, 1});
        glFinish();

        // The second pass begins with them. Everything below is one pass.
        glDisable(GL_SCISSOR_TEST);
        glStencilFunc(GL_EQUAL, 1, 0xff);
        glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 8, 16, 8);
        draw("where stencil is 1", 0, {1, 1, 1, 1});
        glScissor(4, 2, 8, 8);
        glClearDepth(0.75);
        glClearStencil(2);
        clear("clear depth and stencil", GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glStencilFunc(GL_EQUAL, 2, 0xff);
        draw("where the clear was", 2, {1, 1, 0, 1});
        glDisable(GL_STENCIL_TEST);
        glEnable(GL_COLOR_LOGIC_OP);
        glLogicOp(GL_XOR);
        draw("xor behind the clear", 3, {1, 1, 1, 1});
        glEnable(GL_STENCIL_TEST);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 5, 16, 6);
        glClearStencil(5);
        clear("clear stencil", GL_STENCIL_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glStencilFunc(GL_EQUAL, 5, 0xff);
        glLogicOp(GL_AND);
        draw("and in the band", 0, {0, 1, 1, 1});
        glLogicOp(GL_COPY);
        glDisable(GL_COLOR_LOGIC_OP);
        glDisable(GL_STENCIL_TEST);
        glFinish();
        require(glGetError() == GL_NO_ERROR, "gl-mixed: the shared frame raised a GL error");

        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, 0);
        glDeleteFramebuffersEXT(1, &framebuffer);
        glDeleteRenderbuffersEXT(1, &depth);
        glDeleteTextures(1, &color);
        glFinish();
    }

    // Line width and sample coverage, in a pass of four samples.
    void states()
    {
        GLuint framebuffer = 0, color = 0;
        glGenRenderbuffersEXT(1, &color);
        glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, color);
        glRenderbufferStorageMultisampleEXT(GL_RENDERBUFFER_EXT, 4, GL_RGBA8, kSide, kSide);
        glGenFramebuffersEXT(1, &framebuffer);
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffer);
        glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_RENDERBUFFER_EXT, color);
        require(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT, "gl-mixed: samples");
        glEnable(GL_MULTISAMPLE);
        glLineWidth(1);
        draw("line 1", 0, {1, 1, 1, 1}, GL_LINES);
        glLineWidth(5);
        draw("line 5", 0, {1, 1, 1, 1}, GL_LINES);
        glLineWidth(1);
        glEnable(GL_SAMPLE_COVERAGE);
        glSampleCoverage(0.5f, GL_FALSE);
        draw("coverage 0.5", 0, {1, 1, 1, 1});
        glSampleCoverage(0.25f, GL_TRUE);
        draw("coverage 0.25 inverted", 0, {1, 1, 1, 1});
        glDisable(GL_SAMPLE_COVERAGE);
        draw("no coverage", 0, {1, 1, 1, 1});
        glFinish();
        require(glGetError() == GL_NO_ERROR, "gl-mixed: the state frame raised a GL error");
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, 0);
        glDeleteFramebuffersEXT(1, &framebuffer);
        glDeleteRenderbuffersEXT(1, &color);
    }

    ~GL()
    {
        glDeleteProgram(flat);
        glDeleteBuffers(1, &vertices);
        CGLSetCurrentContext(nullptr);
        CGLDestroyContext(context);
    }
};

IOSurfaceRef makeSurface()
{
    return IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(kSide), (id)kIOSurfaceHeight : @(kSide), (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfacePixelFormat : @(uint32_t('BGRA'))
    });
}

// Metal draws, OpenGL draws over it, Metal goes on: one surface, three writers in turn.
void shared(Metal& metal, GL& gl, IOSurfaceRef surface)
{
    id<MTLTexture> view = metal.view(surface);
    metal.fill(view, MTLLoadActionClear, {0, 0, kSide, 4}, {0, 1, 0, 1}, 0xff00ff00, "Metal before");
    gl.frame(surface);
    metal.fill(view, MTLLoadActionLoad, {12, 12, 4, 4}, {0, 0, 0, 1}, 0xff000000, "Metal after");
}

} // namespace glMixed
