/* SPDX-License-Identifier: MIT */
// gltexfmt: one OpenGL texture format through Apple's OpenGL-on-Metal renderer, sampled and checked.
//
// Usage: gltexfmt CASE [FILTER [FETCH [UPLOAD]]]     gltexfmt --list
//   CASE    a texture format (see --list): the GL internal format, client format and type WebRender and
//           ordinary GL apps use (R8, RG8, RGBA8, BGRA8, R16, RG16, the half and single float formats,
//           RGBA32I, depth).
//   FILTER  nearest (default) | linear      GL_TEXTURE_MIN/MAG_FILTER of the texture
//   FETCH   fetch (default) | sample        texelFetch() or texture() at the texel centres
//   UPLOAD  image (default) | sub | pbo     glTexImage2D with data; glTexImage2D(NULL) + glTexSubImage2D;
//                                            the same from a pixel-unpack buffer (WebRender's uploader)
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
enum { kSide = 4, kTexels = kSide * kSide };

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
    fprintf(stderr, "usage: gltexfmt CASE [nearest|linear [fetch|sample [image|sub|pbo]]] | --list\n");
    return 2;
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
    const Case* c = NULL;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i)
        if (!strcmp(argv[1], cases[i].name))
            c = &cases[i];
    const char* filter = argc > 2 ? argv[2] : "nearest";
    const char* fetch = argc > 3 ? argv[3] : "fetch";
    const char* upload = argc > 4 ? argv[4] : "image";
    if (!c || (strcmp(filter, "nearest") && strcmp(filter, "linear")) ||
        (strcmp(fetch, "fetch") && strcmp(fetch, "sample")) ||
        (strcmp(upload, "image") && strcmp(upload, "sub") && strcmp(upload, "pbo")))
        return usage();
    if (c->kind == kInt32 && !strcmp(filter, "linear"))
        filter = "nearest"; // integer textures are never filtered

    CGLPixelFormatAttribute attributes[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
                                            kCGLPFAAccelerated, kCGLPFANoRecovery, (CGLPixelFormatAttribute)0};
    CGLPixelFormatObj pixelFormat = NULL;
    GLint screens = 0;
    if (CGLChoosePixelFormat(attributes, &pixelFormat, &screens) != kCGLNoError || !pixelFormat) {
        fprintf(stderr, "gltexfmt: no accelerated GL 4 core pixel format\n");
        return 2;
    }
    CGLContextObj context = NULL;
    if (CGLCreateContext(pixelFormat, NULL, &context) != kCGLNoError || !context) {
        fprintf(stderr, "gltexfmt: CGLCreateContext failed\n");
        return 2;
    }
    CGLDestroyPixelFormat(pixelFormat);
    CGLSetCurrentContext(context);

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
    if (!strcmp(upload, "image")) {
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint)c->internal, kSide, kSide, 0, c->format, c->type, bytes);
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
    GLuint target = 0, fbo = 0;
    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kSide, kSide, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        printf("gltexfmt case=%s result=ERROR step=framebuffer\n", c->name);
        return 2;
    }

    const char* vs = "#version 410 core\n"
                     "void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
                     "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
    char fs[1024];
    const int integer = c->kind == kInt32;
    snprintf(fs, sizeof fs,
             "#version 410 core\n"
             "uniform %s sTex;\n"
             "out vec4 oColor;\n"
             "void main() { ivec2 p = ivec2(gl_FragCoord.xy);\n"
             "  %s v = %s;\n"
             "  oColor = %s; }\n",
             integer ? "isampler2D" : "sampler2D", integer ? "ivec4" : "vec4",
             !strcmp(fetch, "fetch") ? "texelFetch(sTex, p, 0)" : "texture(sTex, (vec2(p) + 0.5) / 4.0)",
             integer ? "vec4(v) / 255.0" : "v");
    GLuint vertex = compile(GL_VERTEX_SHADER, vs), fragment = compile(GL_FRAGMENT_SHADER, fs);
    if (!vertex || !fragment)
        return 2;
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindFragDataLocation(program, 0, "oColor");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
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
    glDrawArrays(GL_TRIANGLES, 0, 3);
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
