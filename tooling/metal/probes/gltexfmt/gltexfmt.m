/* SPDX-License-Identifier: MIT */
// gltexfmt: one OpenGL texture format through Apple's OpenGL-on-Metal renderer, sampled and checked.
//
// Usage: gltexfmt CASE [FILTER [FETCH [UPLOAD]]]     gltexfmt wr     gltexfmt --list
//   CASE    a texture format (see --list): the GL internal format, client format and type WebRender and
//           ordinary GL apps use (R8, RG8, RGBA8, BGRA8, R16, RG16, the half and single float formats,
//           RGBA32I, depth).
//   FILTER  nearest (default) | linear      GL_TEXTURE_MIN/MAG_FILTER of the texture
//   FETCH   fetch (default) | sample        texelFetch() or texture() at the texel centres, in the fragment shader
//           vfetch                          texelFetch() in the vertex shader (one point per texel): how
//                                            WebRender reads its float and integer data textures
//   UPLOAD  image (default) | sub | pbo     glTexImage2D with data; glTexImage2D(NULL) + glTexSubImage2D;
//                                            the same from a pixel-unpack buffer (WebRender's uploader)
//           pbo-rect | blit-rect             the 4x4 block at (261, 133) of a 512x512 atlas, as WebRender fills its
//                                            texture cache: from a pixel-unpack buffer at an offset with
//                                            GL_UNPACK_ROW_LENGTH 7; or glBlitFramebuffer from a staging
//                                            texture (its batched uploads); depth formats print result=SKIP
//   wr      WebRender's shape instead of one format: two instanced quads whose rectangles and colours the vertex
//           shader reads from RGBA32F and RGBA32I data textures (units 3, 4, 5, 7, 8, filled from a pixel-unpack
//           buffer), times an RGBA8 texture (BGRA upload, unit 0) in the fragment shader, sColor1 declared and
//           unused; checked against the values computed here ("gltexfmt case=wr ... result=...").
// A 4x4 texture with distinct texel values is drawn into a 4x4 RGBA8 framebuffer object and read back.
// One line on stdout: "gltexfmt case=.. filter=.. fetch=.. upload=.. result=OK|ZERO|WRONG|ERROR ...".
// Apple's renderer prints "UNSUPPORTED (log once): ... is unloadable ..." on stderr when it binds its
// zero texture instead of ours: run one case per process (the line is printed once per process).
// Exit status 0 = OK, 1 = the texture read wrong or as zero, 2 = setup error.
#define GL_SILENCE_DEPRECATION 1
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#import <OpenGL/gl3ext.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum Kind { kUnorm8, kUnorm16, kHalf, kFloat, kInt32, kDepth };
typedef struct {
    const char* name;
    GLenum internal, format, type;
    unsigned channels; // client components
    enum Kind kind;
} Case;

static const Case cases[] = {
    {"r8", GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1, kUnorm8},
    {"rg8", GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2, kUnorm8},
    {"rgba8", GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, kUnorm8},
    {"bgra8", GL_RGBA8, GL_BGRA, GL_UNSIGNED_BYTE, 4, kUnorm8},
    {"r16", GL_R16, GL_RED, GL_UNSIGNED_SHORT, 1, kUnorm16},
    {"rg16", GL_RG16, GL_RG, GL_UNSIGNED_SHORT, 2, kUnorm16},
    {"rgba16", GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT, 4, kUnorm16},
    {"r16f", GL_R16F, GL_RED, GL_HALF_FLOAT, 1, kHalf},
    {"rg16f", GL_RG16F, GL_RG, GL_HALF_FLOAT, 2, kHalf},
    {"rgba16f", GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 4, kHalf},
    {"r32f", GL_R32F, GL_RED, GL_FLOAT, 1, kFloat},
    {"rg32f", GL_RG32F, GL_RG, GL_FLOAT, 2, kFloat},
    {"rgba32f", GL_RGBA32F, GL_RGBA, GL_FLOAT, 4, kFloat},
    {"rgba32i", GL_RGBA32I, GL_RGBA_INTEGER, GL_INT, 4, kInt32},
    {"depth16", GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, 1, kDepth},
    {"depth24", GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, 1, kDepth},
    {"depth32f", GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, 1, kDepth},
};
enum { kSide = 4, kTexels = kSide * kSide, kAtlas = 512, kAtlasX = 261, kAtlasY = 133 };

// Texel i, channel c: an 8-bit-exact value in (0, 1], distinct per texel and channel.
static unsigned want8(unsigned i, unsigned c) { return 16u + ((i * 13u + c * 61u) % 224u); }

static uint16_t toHalf(float f)
{
    // Values here are k/255 in (0, 1]: normal halves, no rounding subtleties beyond nearest-even.
    union { float f; uint32_t u; } v = {f};
    const uint32_t sign = (v.u >> 16) & 0x8000u;
    int32_t exp = (int32_t)((v.u >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = v.u & 0x7fffffu;
    if (exp <= 0)
        return (uint16_t)sign;
    uint32_t half = sign | ((uint32_t)exp << 10) | (mant >> 13);
    const uint32_t rest = mant & 0x1fffu;
    if (rest > 0x1000u || (rest == 0x1000u && (half & 1u)))
        ++half;
    return (uint16_t)half;
}

static GLuint compile(GLenum stage, const char* source)
{
    GLuint shader = glCreateShader(stage);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {0};
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        fprintf(stderr, "gltexfmt: shader compile failed: %s\n", log);
        return 0;
    }
    return shader;
}

static int usage(void)
{
    fprintf(stderr, "usage: gltexfmt CASE [nearest|linear [fetch|sample|vfetch [image|sub|pbo|pbo-rect|blit-rect]]] | wr | --list\n");
    return 2;
}

static CGLContextObj makeContext(void)
{
    CGLPixelFormatAttribute attributes[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
                                            kCGLPFAAccelerated, kCGLPFANoRecovery, (CGLPixelFormatAttribute)0};
    CGLPixelFormatObj pixelFormat = NULL;
    GLint screens = 0;
    if (CGLChoosePixelFormat(attributes, &pixelFormat, &screens) != kCGLNoError || !pixelFormat) {
        fprintf(stderr, "gltexfmt: no accelerated GL 4 core pixel format\n");
        return NULL;
    }
    CGLContextObj context = NULL;
    if (CGLCreateContext(pixelFormat, NULL, &context) != kCGLNoError || !context) {
        fprintf(stderr, "gltexfmt: CGLCreateContext failed\n");
        context = NULL;
    }
    CGLDestroyPixelFormat(pixelFormat);
    if (context)
        CGLSetCurrentContext(context);
    return context;
}

// The 4x4 RGBA8 target, bound as the draw framebuffer; 0 when it is not complete.
static GLuint makeTarget(void)
{
    GLuint target = 0, fbo = 0;
    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kSide, kSide, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE ? fbo : 0;
}

static GLuint linkProgram(const char* vs, const char* fs)
{
    GLuint vertex = compile(GL_VERTEX_SHADER, vs), fragment = compile(GL_FRAGMENT_SHADER, fs);
    if (!vertex || !fragment)
        return 0;
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindFragDataLocation(program, 0, "oColor");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    return linked ? program : 0;
}

// A WebRender data texture: storage first, then the texels from a pixel-unpack buffer (WebRender's uploader).
static void dataTexture(GLenum unit, GLenum internal, GLenum format, GLenum type, const void* texels, GLsizei width)
{
    GLuint texture = 0, pbo = 0;
    glGenTextures(1, &texture);
    glActiveTexture(unit);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)internal, width, 1, 0, format, type, NULL);
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
    glBufferData(GL_PIXEL_UNPACK_BUFFER, width * 16, texels, GL_STREAM_DRAW);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, 1, format, type, NULL);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
}

static void bindSampler(GLuint program, const char* name, GLint unit)
{
    const GLint location = glGetUniformLocation(program, name);
    if (location >= 0)
        glUniform1i(location, unit);
}

// gltexfmt wr: WebRender's brush shape (see the usage above). Instance i draws the half i of the target (left,
// right) in colour i of the GPU cache times texel (x & 1, y & 1) of the colour texture.
static int runWebRender(void)
{
    CGLContextObj context = makeContext();
    if (!context)
        return 2;
    if (!makeTarget()) {
        printf("gltexfmt case=wr result=ERROR step=framebuffer\n");
        return 2;
    }
    const float rects[8] = {-1, -1, 0, 1, 0, -1, 1, 1};
    float colours[8];
    for (unsigned i = 0; i < 8; ++i)
        colours[i] = (float)want8(i, 1) / 255.0f;
    const float transform[4] = {1, 1, 0, 0}, task[4] = {0, 0, 0, 0};
    const int32_t headers[8] = {0, 0, 0, 0, 1, 1, 0, 0}; // rect, colour, transform, task of each instance
    uint8_t bgra[16];
    for (unsigned t = 0; t < 4; ++t)
        for (unsigned ch = 0; ch < 4; ++ch)
            bgra[t * 4 + ch] = (uint8_t)want8(t, ch);
    dataTexture(GL_TEXTURE3, GL_RGBA32F, GL_RGBA, GL_FLOAT, colours, 2);
    dataTexture(GL_TEXTURE4, GL_RGBA32F, GL_RGBA, GL_FLOAT, transform, 1);
    dataTexture(GL_TEXTURE5, GL_RGBA32F, GL_RGBA, GL_FLOAT, task, 1);
    dataTexture(GL_TEXTURE7, GL_RGBA32F, GL_RGBA, GL_FLOAT, rects, 2);
    dataTexture(GL_TEXTURE8, GL_RGBA32I, GL_RGBA_INTEGER, GL_INT, headers, 2);
    // The colour texture: 2x2 BGRA8 the way WebRender uploads it (internal RGBA8, BGRA, 8_8_8_8_REV).
    GLuint colour = 0;
    glGenTextures(1, &colour);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, colour);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, bgra);
    const char* vs = "#version 150\n"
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
    const char* fs = "#version 150\n"
        "uniform sampler2D sColor0; uniform sampler2D sColor1;\n"
        "flat in vec4 vColor; out vec4 oColor;\n"
        "void main() { oColor = texelFetch(sColor0, ivec2(gl_FragCoord.xy) & 1, 0) * vColor; }\n";
    const GLuint program = linkProgram(vs, fs);
    if (!program) {
        printf("gltexfmt case=wr result=ERROR step=link\n");
        return 2;
    }
    glUseProgram(program);
    bindSampler(program, "sColor0", 0);
    bindSampler(program, "sColor1", 1);
    bindSampler(program, "sGpuCache", 3);
    bindSampler(program, "sTransformPalette", 4);
    bindSampler(program, "sRenderTasks", 5);
    bindSampler(program, "sPrimitiveHeadersF", 7);
    bindSampler(program, "sPrimitiveHeadersI", 8);
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glViewport(0, 0, kSide, kSide);
    glClearColor(0.5f, 0.5f, 0.5f, 0.5f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 2);
    unsigned char out[kTexels * 4];
    memset(out, 0x7f, sizeof out);
    glReadPixels(0, 0, kSide, kSide, GL_RGBA, GL_UNSIGNED_BYTE, out);
    const GLenum error = glGetError();
    unsigned bad = 0, zero = 0, first = kTexels, expect[kTexels * 4];
    for (unsigned i = 0; i < kTexels; ++i) {
        const unsigned x = i % kSide, y = i / kSide, instance = x >= kSide / 2, texel = (y & 1) * 2 + (x & 1);
        int texelBad = 0, texelZero = 1;
        for (unsigned ch = 0; ch < 4; ++ch) {
            // BGRA bytes B, G, R, A: channel ch of the texture is byte (ch == 3 ? 3 : 2 - ch).
            const unsigned t = want8(texel, ch == 3 ? 3 : 2 - ch), c = want8(instance * 4 + ch, 1);
            expect[i * 4 + ch] = (t * c + 127) / 255;
            const int d = (int)out[i * 4 + ch] - (int)expect[i * 4 + ch];
            if (d > 1 || d < -1)
                texelBad = 1;
            if (out[i * 4 + ch] != 0 && !(ch == 3 && out[i * 4 + ch] == 255))
                texelZero = 0;
        }
        bad += (unsigned)texelBad;
        zero += (unsigned)(texelBad && texelZero);
        if (texelBad && first == kTexels)
            first = i;
    }
    const char* result = error != GL_NO_ERROR ? "ERROR" : !bad ? "OK" : zero == kTexels ? "ZERO" : "WRONG";
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    printf("gltexfmt case=wr result=%s bad=%u/%u", result, bad, (unsigned)kTexels);
    if (first < kTexels)
        printf(" texel=%u got=%u,%u,%u,%u want=%u,%u,%u,%u", first, out[first * 4], out[first * 4 + 1],
               out[first * 4 + 2], out[first * 4 + 3], expect[first * 4], expect[first * 4 + 1], expect[first * 4 + 2],
               expect[first * 4 + 3]);
    printf(" gl=0x%04x renderer=\"%s\"\n", error, renderer ? renderer : "?");
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(context);
    return !strcmp(result, "OK") ? 0 : !strcmp(result, "ERROR") ? 2 : 1;
}

int main(int argc, char** argv)
{
    if (argc < 2)
        return usage();
    if (!strcmp(argv[1], "--list")) {
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i)
            printf("%s\n", cases[i].name);
        return 0;
    }
    if (!strcmp(argv[1], "wr"))
        return runWebRender();
    const Case* c = NULL;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i)
        if (!strcmp(argv[1], cases[i].name))
            c = &cases[i];
    const char* filter = argc > 2 ? argv[2] : "nearest";
    const char* fetch = argc > 3 ? argv[3] : "fetch";
    const char* upload = argc > 4 ? argv[4] : "image";
    if (!c || (strcmp(filter, "nearest") && strcmp(filter, "linear")) ||
        (strcmp(fetch, "fetch") && strcmp(fetch, "sample") && strcmp(fetch, "vfetch")) ||
        (strcmp(upload, "image") && strcmp(upload, "sub") && strcmp(upload, "pbo") && strcmp(upload, "pbo-rect") &&
         strcmp(upload, "blit-rect")))
        return usage();
    if (c->kind == kInt32 && !strcmp(filter, "linear"))
        filter = "nearest"; // integer textures are never filtered

    CGLContextObj context = makeContext();
    if (!context)
        return 2;

    // The source texture.
    unsigned char bytes[kTexels * 4 * 4];
    memset(bytes, 0, sizeof bytes);
    for (unsigned i = 0; i < kTexels; ++i)
        for (unsigned ch = 0; ch < c->channels; ++ch) {
            const unsigned v = want8(i, ch);
            const unsigned slot = i * c->channels + ch;
            switch (c->kind) {
            case kUnorm8: bytes[slot] = (unsigned char)v; break;
            case kUnorm16: ((uint16_t*)bytes)[slot] = (uint16_t)(v * 257u); break;
            case kHalf: ((uint16_t*)bytes)[slot] = toHalf((float)v / 255.0f); break;
            case kFloat: ((float*)bytes)[slot] = (float)v / 255.0f; break;
            case kInt32: ((int32_t*)bytes)[slot] = (int32_t)v; break;
            case kDepth:
                if (c->type == GL_UNSIGNED_SHORT) ((uint16_t*)bytes)[slot] = (uint16_t)(v * 257u);
                else if (c->type == GL_UNSIGNED_INT) ((uint32_t*)bytes)[slot] = v * 16843009u;
                else ((float*)bytes)[slot] = (float)v / 255.0f;
                break;
            }
        }
    GLuint texture = 0, pbo = 0;
    glGenTextures(1, &texture);
    glActiveTexture(GL_TEXTURE1); // Apple's line names the unit: keep the probe on unit 1 like the pad's line
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const GLenum glFilter = !strcmp(filter, "linear") ? GL_LINEAR : GL_NEAREST;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)glFilter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (GLint)glFilter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    const int rect = !strcmp(upload, "pbo-rect") || !strcmp(upload, "blit-rect");
    const int side = rect ? kAtlas : kSide, x0 = rect ? kAtlasX : 0, y0 = rect ? kAtlasY : 0;
    const size_t texelBytes = (size_t)c->channels * (c->kind == kUnorm8 ? 1 : c->kind == kUnorm16 || c->kind == kHalf ? 2
                                                     : c->kind == kDepth && c->type == GL_UNSIGNED_SHORT ? 2 : 4);
    if (!strcmp(upload, "blit-rect") && c->kind == kDepth) {
        printf("gltexfmt case=%s filter=%s fetch=%s upload=%s result=SKIP (no colour blit of a depth format)\n", c->name,
               filter, fetch, upload);
        return 0;
    }
    if (!strcmp(upload, "image")) {
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint)c->internal, kSide, kSide, 0, c->format, c->type, bytes);
    } else if (!strcmp(upload, "pbo-rect")) {
        // The block's rows 7 texels apart in the buffer, the first one 5 texels in.
        enum { kRowLength = kSide + 3, kSkip = 5 };
        unsigned char staged[(kSkip + kRowLength * kSide) * 16];
        memset(staged, 0, sizeof staged);
        for (unsigned row = 0; row < kSide; ++row)
            memcpy(staged + (kSkip + row * kRowLength) * texelBytes, bytes + row * kSide * texelBytes, kSide * texelBytes);
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint)c->internal, kAtlas, kAtlas, 0, c->format, c->type, NULL);
        glGenBuffers(1, &pbo);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
        glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)((kSkip + kRowLength * kSide) * texelBytes), staged,
                     GL_STREAM_DRAW);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, kRowLength);
        glTexSubImage2D(GL_TEXTURE_2D, 0, kAtlasX, kAtlasY, kSide, kSide, c->format, c->type,
                        (const void*)(uintptr_t)(kSkip * texelBytes));
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    } else if (!strcmp(upload, "blit-rect")) {
        // A 16x16 staging texture holds the block at (5, 3); the blit moves it into the atlas.
        GLuint staging = 0, fbos[2] = {0, 0};
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint)c->internal, kAtlas, kAtlas, 0, c->format, c->type, NULL);
        glActiveTexture(GL_TEXTURE2);
        glGenTextures(1, &staging);
        glBindTexture(GL_TEXTURE_2D, staging);
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint)c->internal, 16, 16, 0, c->format, c->type, NULL);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 5, 3, kSide, kSide, c->format, c->type, bytes);
        glGenFramebuffers(2, fbos);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbos[0]);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, staging, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbos[1]);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
            glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            printf("gltexfmt case=%s filter=%s fetch=%s upload=%s result=ERROR step=blit-framebuffer\n", c->name, filter,
                   fetch, upload);
            return 2;
        }
        glBlitFramebuffer(5, 3, 5 + kSide, 3 + kSide, kAtlasX, kAtlasY, kAtlasX + kSide, kAtlasY + kSide,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(2, fbos);
        glDeleteTextures(1, &staging);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, texture);
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint)c->internal, kSide, kSide, 0, c->format, c->type, NULL);
        const void* source = bytes;
        if (!strcmp(upload, "pbo")) {
            glGenBuffers(1, &pbo);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
            glBufferData(GL_PIXEL_UNPACK_BUFFER, sizeof bytes, bytes, GL_STREAM_DRAW);
            source = NULL;
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kSide, kSide, c->format, c->type, source);
        if (pbo)
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        printf("gltexfmt case=%s filter=%s fetch=%s upload=%s result=ERROR gl=0x%04x step=texture\n", c->name, filter,
               fetch, upload, error);
        return 2;
    }

    // The target: 4x4 RGBA8.
    if (!makeTarget()) {
        printf("gltexfmt case=%s result=ERROR step=framebuffer\n", c->name);
        return 2;
    }

    const int integer = c->kind == kInt32;
    const int vertexFetch = !strcmp(fetch, "vfetch");
    char vs[1024], fs[1024], offset[48] = "", lookup[160];
    // Without an atlas offset the shader text stays exactly as dm-124 (cases/124-gl-data-textures.inc) copies it.
    if (rect)
        snprintf(offset, sizeof offset, " + ivec2(%d, %d)", x0, y0);
    if (!strcmp(fetch, "fetch"))
        snprintf(lookup, sizeof lookup, "texelFetch(sTex, p%s, 0)", offset);
    else if (rect)
        snprintf(lookup, sizeof lookup, "texture(sTex, (vec2(p%s) + 0.5) / %d.0)", offset, side);
    else
        snprintf(lookup, sizeof lookup, "texture(sTex, (vec2(p) + 0.5) / 4.0)");
    if (vertexFetch) {
        // One point per texel at its pixel centre; the vertex shader reads the texel, the fragment shader
        // writes what the vertex shader passed on.
        snprintf(vs, sizeof vs,
                 "#version 410 core\n"
                 "uniform %s sTex;\n"
                 "flat out vec4 vColor;\n"
                 "void main() { ivec2 p = ivec2(gl_VertexID & 3, gl_VertexID >> 2);\n"
                 "  %s v = texelFetch(sTex, p%s, 0);\n"
                 "  vColor = %s;\n"
                 "  gl_Position = vec4((vec2(p) + 0.5) * 0.5 - 1.0, 0.0, 1.0); gl_PointSize = 1.0; }\n",
                 integer ? "isampler2D" : "sampler2D", integer ? "ivec4" : "vec4", offset,
                 integer ? "vec4(v) / 255.0" : "v");
        snprintf(fs, sizeof fs,
                 "#version 410 core\n"
                 "flat in vec4 vColor;\n"
                 "out vec4 oColor;\n"
                 "void main() { oColor = vColor; }\n");
    } else {
        snprintf(vs, sizeof vs,
                 "#version 410 core\n"
                 "void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
                 "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n");
        snprintf(fs, sizeof fs,
                 "#version 410 core\n"
                 "uniform %s sTex;\n"
                 "out vec4 oColor;\n"
                 "void main() { ivec2 p = ivec2(gl_FragCoord.xy);\n"
                 "  %s v = %s;\n"
                 "  oColor = %s; }\n",
                 integer ? "isampler2D" : "sampler2D", integer ? "ivec4" : "vec4", lookup, integer ? "vec4(v) / 255.0" : "v");
    }
    const GLuint program = linkProgram(vs, fs);
    if (!program) {
        printf("gltexfmt case=%s result=ERROR step=link\n", c->name);
        return 2;
    }
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "sTex"), 1);
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glViewport(0, 0, kSide, kSide);
    glClearColor(0.5f, 0.5f, 0.5f, 0.5f); // neither the zero texture nor any expected texel
    glClear(GL_COLOR_BUFFER_BIT);
    if (vertexFetch) {
        glEnable(GL_PROGRAM_POINT_SIZE);
        glDrawArrays(GL_POINTS, 0, kTexels);
    } else {
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    unsigned char out[kTexels * 4];
    memset(out, 0x7f, sizeof out);
    glReadPixels(0, 0, kSide, kSide, GL_RGBA, GL_UNSIGNED_BYTE, out);
    error = glGetError();

    unsigned bad = 0, zero = 0, first = kTexels;
    unsigned expect[kTexels * 4];
    for (unsigned i = 0; i < kTexels; ++i) {
        for (unsigned ch = 0; ch < 4; ++ch) {
            unsigned e;
            if (ch < c->channels)
                e = want8(i, c->format == GL_BGRA && ch != 1 && ch != 3 ? 2 - ch : ch); // BGRA bytes: B, G, R, A
            else
                e = ch == 3 ? (integer ? 1u : 255u) : 0u; // missing G/B read 0, missing A reads 1
            if (c->kind == kDepth)
                e = ch == 0 ? want8(i, 0) : (ch == 3 ? 255u : 0u);
            if (c->kind == kInt32 && ch < c->channels)
                e = want8(i, ch);
            if (c->kind == kInt32 && ch >= c->channels)
                e = ch == 3 ? 0u : 0u;
            expect[i * 4 + ch] = e;
        }
        int texelBad = 0, texelZero = 1;
        for (unsigned ch = 0; ch < 4; ++ch) {
            const int d = (int)out[i * 4 + ch] - (int)expect[i * 4 + ch];
            if (d > 1 || d < -1)
                texelBad = 1;
            if (out[i * 4 + ch] != 0 && !(ch == 3 && out[i * 4 + ch] == 255))
                texelZero = 0;
        }
        bad += (unsigned)texelBad;
        zero += (unsigned)(texelBad && texelZero);
        if (texelBad && first == kTexels)
            first = i;
    }
    const char* result = error != GL_NO_ERROR ? "ERROR" : !bad ? "OK" : zero == kTexels ? "ZERO" : "WRONG";
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    printf("gltexfmt case=%s filter=%s fetch=%s upload=%s result=%s bad=%u/%u", c->name, filter, fetch, upload, result,
           bad, (unsigned)kTexels);
    if (first < kTexels)
        printf(" texel=%u got=%u,%u,%u,%u want=%u,%u,%u,%u", first, out[first * 4], out[first * 4 + 1],
               out[first * 4 + 2], out[first * 4 + 3], expect[first * 4], expect[first * 4 + 1], expect[first * 4 + 2],
               expect[first * 4 + 3]);
    printf(" gl=0x%04x renderer=\"%s\"\n", error, renderer ? renderer : "?");
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(context);
    return !strcmp(result, "OK") ? 0 : !strcmp(result, "ERROR") ? 2 : 1;
}
