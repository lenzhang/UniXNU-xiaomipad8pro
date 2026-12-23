/* SPDX-License-Identifier: MIT */

// dm-124: WebRender's textures through Apple's OpenGL renderer on the Direct device (W-093).
//   WebRender (Firefox's GL backend) reads its per-primitive data from RGBA32F and RGBA32I textures in the vertex
//   shader and its colour from an RGBA8 texture in the fragment shader, every sampler on a fixed unit. Apple's
//   renderer maps each texture argument of a pipeline's reflection to a GL sampler: a vertex-stage argument by
//   its name ("vs_tex_<n>", processReflection, renderer 91.7 0x8b18), a fragment one by name unless the GL plugin
//   return data has a LinkerScript_module; a sampler with no Metal texture gets Apple's zero texture and the line
//   "UNSUPPORTED (log once): POSSIBLE ISSUE: unit N ... is unloadable ..." on stderr.
//   This case draws gltexfmt's three shapes (tooling/metal/probes/gltexfmt: rgba32f fetch, rgba32f vfetch, wr) on
//   the Direct device and requires the reflection Apple's own GPU gives for them (measured on a Mac with
//   gltexfmt's host proxy, GLTEXFMT_REFLECT=1) and no "unloadable" line. The host engine does not run shaders:
//   the pixels are gltexfmt's check, on a Mac and on the tablet.
#define GL_SILENCE_DEPRECATION 1
// dm-97 and dm-104 include the legacy gl.h in the same translation unit; this case uses the core entry points.
#define GL_DO_NOT_WARN_IF_MULTI_GL_VERSION_HEADERS_INCLUDED 1
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#include <fcntl.h>
#include <unistd.h>

namespace dm124Fixture {

using NewPipeline = id (*)(id, SEL, MTLRenderPipelineDescriptor*, MTLPipelineOption,
                           MTLAutoreleasedRenderPipelineReflection*, NSError**);
NewPipeline originalNewPipeline = nullptr;
std::vector<std::string>* reflected = nullptr;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
void recordArguments(const char* stage, NSArray<MTLArgument*>* arguments)
{
    for (MTLArgument* argument in arguments) {
        if (argument.type != MTLArgumentTypeTexture)
            continue;
        char line[256];
        snprintf(line, sizeof line, "%s %s index=%lu active=%d type=%lu", stage, argument.name.UTF8String,
                 (unsigned long)argument.index, argument.isActive, (unsigned long)argument.textureDataType);
        reflected->push_back(line);
    }
}

id newPipeline(id device, SEL selector, MTLRenderPipelineDescriptor* descriptor, MTLPipelineOption options,
               MTLAutoreleasedRenderPipelineReflection* reflection, NSError** error)
{
    id state = originalNewPipeline(device, selector, descriptor, options, reflection, error);
    if (reflected && reflection && *reflection) {
        recordArguments("vertex", (*reflection).vertexArguments);
        recordArguments("fragment", (*reflection).fragmentArguments);
    }
    return state;
}
#pragma clang diagnostic pop

// Apple's renderer writes its line to stderr: a file holds it while GL runs, then it is passed on.
struct StderrCapture {
    std::string path;
    int saved = -1, file = -1;
    StderrCapture()
    {
        const char* tmp = getenv("TMPDIR");
        path = std::string(tmp ? tmp : "/tmp/") + "dm124-stderr.txt";
        fflush(stderr);
        saved = dup(STDERR_FILENO);
        file = open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0600);
        require(saved >= 0 && file >= 0, "dm124 stderr capture");
        dup2(file, STDERR_FILENO);
    }
    std::string finish()
    {
        std::string text;
        if (file < 0)
            return text;
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);
        lseek(file, 0, SEEK_SET);
        char chunk[4096];
        for (ssize_t n; (n = read(file, chunk, sizeof chunk)) > 0;)
            text.append(chunk, size_t(n));
        close(file);
        unlink(path.c_str());
        file = -1;
        fputs(text.c_str(), stderr);
        return text;
    }
    ~StderrCapture() { finish(); }
};

GLuint compile(GLenum kind, const char* text)
{
    GLuint object = glCreateShader(kind);
    glShaderSource(object, 1, &text, nullptr);
    glCompileShader(object);
    GLint ok = 0;
    glGetShaderiv(object, GL_COMPILE_STATUS, &ok);
    require(ok, "dm124 shader compile");
    return object;
}

GLuint link(const char* vertex, const char* fragment)
{
    GLuint program = glCreateProgram();
    glAttachShader(program, compile(GL_VERTEX_SHADER, vertex));
    glAttachShader(program, compile(GL_FRAGMENT_SHADER, fragment));
    glBindFragDataLocation(program, 0, "oColor");
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    require(ok, "dm124 program link");
    glUseProgram(program);
    return program;
}

void sampler(GLuint program, const char* name, GLint unit)
{
    const GLint location = glGetUniformLocation(program, name);
    if (location >= 0)
        glUniform1i(location, unit);
}

GLuint texture(GLenum unit, GLenum internal, GLenum format, GLenum type, const void* texels, GLsizei width)
{
    GLuint object = 0, pbo = 0;
    glGenTextures(1, &object);
    glActiveTexture(unit);
    glBindTexture(GL_TEXTURE_2D, object);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)internal, width, 1, 0, format, type, nullptr);
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
    // The upload names width texels of the format's own size: 16 bytes for RGBA32F / RGBA32I, 4 for BGRA8.
    const GLsizeiptr texel = type == GL_UNSIGNED_INT_8_8_8_8_REV ? 4 : 16;
    glBufferData(GL_PIXEL_UNPACK_BUFFER, width * texel, texels, GL_STREAM_DRAW);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, 1, format, type, nullptr);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glDeleteBuffers(1, &pbo);
    return object;
}

// gltexfmt's shaders, character for character (gltexfmt.m: the fetch and vfetch shapes for a float texture, wr).
const char* fullVertex = "#version 410 core\n"
    "void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
const char* fetchFragment = "#version 410 core\n"
    "uniform sampler2D sTex;\n"
    "out vec4 oColor;\n"
    "void main() { ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "  vec4 v = texelFetch(sTex, p, 0);\n"
    "  oColor = v; }\n";
const char* fetchVertex = "#version 410 core\n"
    "uniform sampler2D sTex;\n"
    "flat out vec4 vColor;\n"
    "void main() { ivec2 p = ivec2(gl_VertexID & 3, gl_VertexID >> 2);\n"
    "  vec4 v = texelFetch(sTex, p, 0);\n"
    "  vColor = v;\n"
    "  gl_Position = vec4((vec2(p) + 0.5) * 0.5 - 1.0, 0.0, 1.0); gl_PointSize = 1.0; }\n";
const char* flatFragment = "#version 410 core\n"
    "flat in vec4 vColor;\n"
    "out vec4 oColor;\n"
    "void main() { oColor = vColor; }\n";
const char* brushVertex = "#version 150\n"
    "uniform sampler2D sGpuCache; uniform sampler2D sTransformPalette; uniform sampler2D sRenderTasks;\n"
    "uniform sampler2D sPrimitiveHeadersF; uniform isampler2D sPrimitiveHeadersI;\n"
    "flat out vec4 vColor;\n"
    "void main() { ivec4 h = texelFetch(sPrimitiveHeadersI, ivec2(gl_InstanceID, 0), 0);\n"
    "  vec4 rect = texelFetch(sPrimitiveHeadersF, ivec2(h.x, 0), 0);\n"
    "  vColor = texelFetch(sGpuCache, ivec2(h.y, 0), 0);\n"
    "  vec4 t = texelFetch(sTransformPalette, ivec2(h.z, 0), 0);\n"
    "  vec4 task = texelFetch(sRenderTasks, ivec2(h.w, 0), 0);\n"
    "  vec2 corner = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
    "  gl_Position = vec4(mix(rect.xy, rect.zw, corner) * t.xy + task.xy, 0.0, 1.0); }\n";
const char* brushFragment = "#version 150\n"
    "uniform sampler2D sColor0; uniform sampler2D sColor1;\n"
    "flat in vec4 vColor; out vec4 oColor;\n"
    "void main() { oColor = texelFetch(sColor0, ivec2(gl_FragCoord.xy) & 1, 0) * vColor; }\n";

// Apple M5 Pro, macOS 27.2.1, renderer 91.7 (gltexfmt-proxy GLTEXFMT_FAMILIES=real GLTEXFMT_ANSWERS=real).
const std::vector<std::string> appleReflection = {
    "program fetch",
    "fragment fs_tex_0 index=0 active=1 type=3",
    "program vfetch",
    "vertex vs_tex_0 index=0 active=1 type=3",
    "program wr",
    "vertex vs_tex_0 index=0 active=1 type=29",
    "vertex vs_tex_1 index=1 active=1 type=3",
    "vertex vs_tex_2 index=2 active=1 type=3",
    "vertex vs_tex_3 index=3 active=1 type=3",
    "vertex vs_tex_4 index=4 active=1 type=3",
    "fragment fs_tex_0 index=0 active=1 type=3",
};

} // namespace dm124Fixture

static void dm124(id<MTLDevice> device, char**)
{
    using namespace dm124Fixture;
    auto handDevice = symbol<decltype(&::piano_phase3_host_gl_device)>("piano_phase3_host_gl_device");
    auto handed = symbol<decltype(&::piano_phase3_host_gl_device_handed)>("piano_phase3_host_gl_device_handed");
    handDevice((__bridge void*)device);
    setenv("GLR_OVERRIDE_MTL_INDEX", "0", 1);

    Method method = class_getInstanceMethod(object_getClass(device),
                                            @selector(newRenderPipelineStateWithDescriptor:options:reflection:error:));
    require(method != nullptr, "dm124 the Direct device has no render pipeline method");
    std::vector<std::string> lines;
    reflected = &lines;
    originalNewPipeline = (NewPipeline)method_setImplementation(method, (IMP)newPipeline);
    GLenum error = GL_NO_ERROR;
    std::string text;
    {
        StderrCapture capture;
        @autoreleasepool {
            const CGLPixelFormatAttribute attributes[] = {kCGLPFAOpenGLProfile,
                                                          (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
                                                          kCGLPFAAccelerated, kCGLPFANoRecovery,
                                                          (CGLPixelFormatAttribute)0};
            CGLPixelFormatObj format = nullptr;
            GLint count = 0;
            require(CGLChoosePixelFormat(attributes, &format, &count) == kCGLNoError && format, "dm124 pixel format");
            CGLContextObj context = nullptr;
            require(CGLCreateContext(format, nullptr, &context) == kCGLNoError && context, "dm124 context");
            CGLDestroyPixelFormat(format);
            CGLSetCurrentContext(context);

            GLuint target = 0, framebuffer = 0, vao = 0;
            glActiveTexture(GL_TEXTURE0);
            glGenTextures(1, &target);
            glBindTexture(GL_TEXTURE_2D, target);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glGenFramebuffers(1, &framebuffer);
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
            require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "dm124 framebuffer");
            glGenVertexArrays(1, &vao);
            glBindVertexArray(vao);
            glViewport(0, 0, 4, 4);

            const float floats[8] = {-1, -1, 0, 1, 0, -1, 1, 1};
            const float unit[4] = {1, 1, 0, 0}, zero[4] = {0, 0, 0, 0};
            const int32_t headers[8] = {0, 0, 0, 0, 1, 1, 0, 0};
            const uint8_t bgra[16] = {16, 77, 138, 199, 29, 90, 151, 212, 42, 103, 164, 225, 55, 116, 177, 238};
            const GLuint textures[] = {
                texture(GL_TEXTURE1, GL_RGBA32F, GL_RGBA, GL_FLOAT, floats, 2),
                texture(GL_TEXTURE3, GL_RGBA32F, GL_RGBA, GL_FLOAT, floats, 2),
                texture(GL_TEXTURE4, GL_RGBA32F, GL_RGBA, GL_FLOAT, unit, 1),
                texture(GL_TEXTURE5, GL_RGBA32F, GL_RGBA, GL_FLOAT, zero, 1),
                texture(GL_TEXTURE7, GL_RGBA32F, GL_RGBA, GL_FLOAT, floats, 2),
                texture(GL_TEXTURE8, GL_RGBA32I, GL_RGBA_INTEGER, GL_INT, headers, 2),
                texture(GL_TEXTURE0, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, bgra, 4),
            };
            std::vector<GLuint> programs;
            lines.push_back("program fetch");
            programs.push_back(link(fullVertex, fetchFragment));
            sampler(programs.back(), "sTex", 1);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            lines.push_back("program vfetch");
            programs.push_back(link(fetchVertex, flatFragment));
            sampler(programs.back(), "sTex", 1);
            glEnable(GL_PROGRAM_POINT_SIZE);
            glDrawArrays(GL_POINTS, 0, 16);
            glFinish();
            lines.push_back("program wr");
            programs.push_back(link(brushVertex, brushFragment));
            sampler(programs.back(), "sColor0", 0);
            sampler(programs.back(), "sColor1", 1);
            sampler(programs.back(), "sGpuCache", 3);
            sampler(programs.back(), "sTransformPalette", 4);
            sampler(programs.back(), "sRenderTasks", 5);
            sampler(programs.back(), "sPrimitiveHeadersF", 7);
            sampler(programs.back(), "sPrimitiveHeadersI", 8);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 2);
            glFinish();
            error = glGetError();

            glUseProgram(0);
            for (GLuint program : programs)
                glDeleteProgram(program);
            glDeleteTextures(GLsizei(sizeof textures / sizeof textures[0]), textures);
            glDeleteVertexArrays(1, &vao);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &framebuffer);
            glDeleteTextures(1, &target);
            CGLSetCurrentContext(nullptr);
            CGLDestroyContext(context);
        }
        text = capture.finish();
    }
    method_setImplementation(method, (IMP)originalNewPipeline);
    reflected = nullptr;

    for (const auto& line : lines)
        printf("dm124 reflect %s\n", line.c_str());
    const bool unloadable = text.find("is unloadable") != std::string::npos;
    printf("dm124 OpenGL data textures on the Direct device: device handed %u time(s), gl error 0x%04x, %zu reflection "
           "line(s), unloadable line %s\n", handed(), error, lines.size(), unloadable ? "PRINTED" : "absent");
    require(handed() > 0, "dm124 the GL renderer did not take the Direct device");
    require(error == GL_NO_ERROR, "dm124 a GL draw raised an error");
    require(lines == appleReflection, "dm124 the Direct reflection of a GL pipeline differs from Apple's GPU");
    require(!unloadable, "dm124 Apple's renderer found a bound texture unloadable on the Direct device");
}
