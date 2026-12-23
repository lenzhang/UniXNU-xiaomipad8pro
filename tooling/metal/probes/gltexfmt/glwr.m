/* SPDX-License-Identifier: MIT */
// glwr: the GL operations Firefox's WebRender (162, macOS native GL, native compositor) uses beyond the gltexfmt matrix,
// one per process through Apple's OpenGL-on-Metal renderer, each read back against values computed here (W-093).
// Usage: glwr MODE | glwr --list
//   tile-T-D-C[-big|-shared]  one picture-cache tile the way WebRender draws it:
//       T  tex   an RGBA8 GL_TEXTURE_2D colour attachment (WebRender's own render targets)
//          ios   a BGRA IOSurface bound to GL_TEXTURE_RECTANGLE with CGLTexImageIOSurface2D (RGBA, BGRA,
//                UNSIGNED_INT_8_8_8_8_REV), as Firefox's SurfacePoolCA does for every native-compositor tile
//       D  none | d24 (DEPTH_COMPONENT24 renderbuffer, WebRender's own) | d24s8 (one DEPTH24_STENCIL8 renderbuffer
//          on the depth and the stencil attachment: MozFramebuffer's packed depth-stencil) | d32f
//       C  full  glClear of colour and depth 1.0 over the whole target
//          scis  the target first filled with another colour and depth 0.0, then WebRender's dirty-rect clear:
//                glScissor + glClear of colour and depth 1.0 inside the dirty rect only
//       then the opaque pass (LEQUAL, depth writes, no blending: a red quad over the left half at depth 0.6) and the
//       alpha pass (LEQUAL, no depth writes, premultiplied ONE / ONE_MINUS_SRC_ALPHA: half-transparent green over the
//       top half at 0.4, half-transparent blue over the bottom half at 0.8, behind the red).
//       -big     1024x512 (Firefox's tile size) instead of 64x64
//       -shared  two tiles in turn on one depth renderbuffer (SurfacePoolCA shares it between tiles of one size);
//                the second tile is checked
//       ios rows also read the IOSurface with the CPU after glFlush (what CoreAnimation is handed) and after glFinish
//   copy-bgra8 | copy-r8   WebRender's batched texture upload: a 40x40 staging texture filled from a pixel-unpack
//       buffer with GL_UNPACK_ROW_LENGTH (256-byte rows), copied by an instanced ps_copy draw into two places of a
//       2048x2048 texture-cache page (render to texture, contents kept), then sampled with texture() like a glyph
//   dual        dual-source blending (subpixel text): ONE, ONE_MINUS_SRC1_COLOR over a known colour
//   ivec4       per-instance integer attributes (glVertexAttribIPointer, divisor 1) indexing RGBA32F data textures,
//               drawn with glDrawElementsInstanced and 16-bit indices (WebRender's instanced primitive draws)
//   rect-sample an IOSurface filled by the CPU, bound to GL_TEXTURE_RECTANGLE and sampled with sampler2DRect
//               (external images: canvas, video, snapshots)
//   seq-*       which state change between two draws of one pass loses a draw, on a 64x64 RGBA8 target cleared grey:
//               an opaque red quad over the left half, then a quad over the top half and one over the bottom half:
//       blendon         blending turned on (ONE, ONE_MINUS_SRC_ALPHA) after the red; half-transparent green and blue
//       blendon-opaque  the same with opaque green and blue (blending on, the result replaces)
//       blendzero       blending on with ONE, ZERO; opaque green and blue
//       uniforms        no blending at all, only the uniforms change between the draws
//       mask            no blending; glDepthMask(GL_FALSE) after the red (no depth buffer attached)
//       always          blending on from the start, nothing changes between the draws but the uniforms
//       sacrifice       as blendon, with a fully transparent quad drawn first after the change
//       prog            no blending; green and blue drawn by a second program
//     these rows also print the colour at the middle of each quarter (q=top-left/top-right/bottom-left/bottom-right)
// Output: "glwr mode=M result=OK|WRONG|ERROR bad=N/T [first=x,y got=r,g,b,a want=r,g,b,a] [cpu=.. cpufin=..]
//          gl=0x.... renderer=..."; exit 0 OK, 1 WRONG, 2 setup error.
#define GL_SILENCE_DEPRECATION 1
#import <IOSurface/IOSurface.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* const kModes[] = {
    "tile-tex-none-full", "tile-tex-none-scis", "tile-tex-d24-full", "tile-tex-d24-scis", "tile-tex-d24s8-full",
    "tile-tex-d24s8-scis", "tile-tex-d32f-full", "tile-tex-d32f-scis", "tile-ios-none-full", "tile-ios-none-scis",
    "tile-ios-d24-full", "tile-ios-d24-scis", "tile-ios-d24s8-full", "tile-ios-d24s8-scis", "tile-ios-d32f-full",
    "tile-ios-d32f-scis", "tile-tex-d24-scis-big", "tile-ios-d24s8-scis-big", "tile-ios-d24s8-scis-shared",
    "copy-bgra8", "copy-r8", "dual", "ivec4", "rect-sample", "seq-blendon", "seq-blendon-opaque", "seq-blendzero",
    "seq-uniforms", "seq-mask", "seq-always", "seq-sacrifice", "seq-prog", "depth-ndc"};

static CGLContextObj gContext;

static int makeContext(void)
{
    CGLPixelFormatAttribute a[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
                                   kCGLPFAAccelerated, kCGLPFANoRecovery, (CGLPixelFormatAttribute)0};
    CGLPixelFormatObj pf = NULL;
    GLint screens = 0;
    if (CGLChoosePixelFormat(a, &pf, &screens) != kCGLNoError || !pf)
        return 0;
    if (CGLCreateContext(pf, NULL, &gContext) != kCGLNoError)
        gContext = NULL;
    CGLDestroyPixelFormat(pf);
    if (gContext)
        CGLSetCurrentContext(gContext);
    return gContext != NULL;
}

static GLuint compile(GLenum stage, const char* src)
{
    GLuint s = glCreateShader(stage);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "glwr: compile: %s\n", log);
        return 0;
    }
    return s;
}

static GLuint link2(const char* vs, const char* fs)
{
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f)
        return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "glwr: link: %s\n", log);
        return 0;
    }
    return p;
}

// ------------------------------------------------------------------------------------------------ result line
typedef struct {
    unsigned bad, total, first;
    unsigned char got[4], want[4];
} Check;

// Compare w x h RGBA8 rows (y up) against the expectation, tolerance 2 per channel.
static Check compare(const unsigned char* got, const unsigned char* want, unsigned w, unsigned h)
{
    Check c = {0, w * h, w * h, {0}, {0}};
    for (unsigned i = 0; i < w * h; ++i) {
        int bad = 0;
        for (unsigned ch = 0; ch < 4; ++ch) {
            const int d = (int)got[4 * i + ch] - (int)want[4 * i + ch];
            bad |= d > 2 || d < -2;
        }
        if (bad && c.first == c.total) {
            c.first = i;
            memcpy(c.got, got + 4 * i, 4);
            memcpy(c.want, want + 4 * i, 4);
        }
        c.bad += (unsigned)bad;
    }
    return c;
}

static int finish(const char* mode, Check c, unsigned w, const char* extra)
{
    const GLenum err = glGetError();
    const char* r = (const char*)glGetString(GL_RENDERER);
    const char* result = err ? "ERROR" : c.bad ? "WRONG" : "OK";
    printf("glwr mode=%s result=%s bad=%u/%u", mode, result, c.bad, c.total);
    if (c.bad)
        printf(" first=%u,%u got=%u,%u,%u,%u want=%u,%u,%u,%u", c.first % w, c.first / w, c.got[0], c.got[1], c.got[2],
               c.got[3], c.want[0], c.want[1], c.want[2], c.want[3]);
    printf("%s gl=0x%04x renderer=\"%s\"\n", extra ? extra : "", (unsigned)err, r ? r : "?");
    return err ? 2 : c.bad ? 1 : 0;
}

static int setupError(const char* mode, const char* step)
{
    printf("glwr mode=%s result=ERROR step=%s\n", mode, step);
    return 2;
}

// ------------------------------------------------------------------------------------------------ quads
static GLuint gQuad, gQuadRect, gQuadDepth, gQuadColor;

// variant 1: another program with the same result (its fragment function differs, so the pipeline differs).
static int quadProgram(int variant)
{
    gQuad = link2("#version 410 core\nuniform vec4 uRect; uniform float uDepth;\n"
                  "void main() { vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
                  "  gl_Position = vec4(mix(uRect.xy, uRect.zw, c), uDepth * 2.0 - 1.0, 1.0); }\n",
                  variant ? "#version 410 core\nuniform vec4 uColor; out vec4 oColor;\n"
                            "void main() { oColor = clamp(uColor, 0.0, 1.0); }\n"
                          : "#version 410 core\nuniform vec4 uColor; out vec4 oColor;\nvoid main() { oColor = uColor; }\n");
    if (!gQuad)
        return 0;
    gQuadRect = (GLuint)glGetUniformLocation(gQuad, "uRect");
    gQuadDepth = (GLuint)glGetUniformLocation(gQuad, "uDepth");
    gQuadColor = (GLuint)glGetUniformLocation(gQuad, "uColor");
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    return 1;
}

// A quad over pixels [x0, x1) x [y0, y1) of a w x h target at depth d, colour rgba (0..255).
static void quad(unsigned w, unsigned h, unsigned x0, unsigned y0, unsigned x1, unsigned y1, float d, const float* rgba)
{
    glUseProgram(gQuad);
    glUniform4f((GLint)gQuadRect, 2.0f * x0 / w - 1.0f, 2.0f * y0 / h - 1.0f, 2.0f * x1 / w - 1.0f, 2.0f * y1 / h - 1.0f);
    glUniform1f((GLint)gQuadDepth, d);
    glUniform4f((GLint)gQuadColor, rgba[0] / 255.0f, rgba[1] / 255.0f, rgba[2] / 255.0f, rgba[3] / 255.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// ------------------------------------------------------------------------------------------------ tiles
typedef struct {
    unsigned w, h;
    double* color; // w * h * 4, 0..255
    double* depth; // w * h
    int hasDepth;
} Model;

static void modelFill(Model* m, unsigned x0, unsigned y0, unsigned x1, unsigned y1, const float* rgba, double depth,
                      int color, int withDepth)
{
    for (unsigned y = y0; y < y1; ++y)
        for (unsigned x = x0; x < x1; ++x) {
            if (color)
                for (unsigned ch = 0; ch < 4; ++ch)
                    m->color[4 * (y * m->w + x) + ch] = rgba[ch];
            if (withDepth && m->hasDepth)
                m->depth[y * m->w + x] = depth;
        }
}

static void modelQuad(Model* m, unsigned x0, unsigned y0, unsigned x1, unsigned y1, double d, const float* rgba, int blend,
                      int depthWrite)
{
    for (unsigned y = y0; y < y1; ++y)
        for (unsigned x = x0; x < x1; ++x) {
            double* c = m->color + 4 * (y * m->w + x);
            if (m->hasDepth && !(d <= m->depth[y * m->w + x]))
                continue;
            const double keep = blend ? 1.0 - rgba[3] / 255.0 : 0.0;
            for (unsigned ch = 0; ch < 4; ++ch)
                c[ch] = rgba[ch] + c[ch] * keep;
            if (m->hasDepth && depthWrite)
                m->depth[y * m->w + x] = d;
        }
}

typedef struct {
    GLuint fbo, tex;
    IOSurfaceRef surface;
} Tile;

static int makeTile(Tile* t, int ios, unsigned w, unsigned h, GLuint depthRb, GLenum depthFormat)
{
    memset(t, 0, sizeof *t);
    glGenTextures(1, &t->tex);
    GLenum target = GL_TEXTURE_2D;
    if (ios) {
        target = GL_TEXTURE_RECTANGLE;
        int width = (int)w, height = (int)h, bpe = 4, fourcc = 0x42475241; // 'BGRA', kCVPixelFormatType_32BGRA
        CFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &width), nh = CFNumberCreate(NULL, kCFNumberIntType, &height),
                    nb = CFNumberCreate(NULL, kCFNumberIntType, &bpe), nf = CFNumberCreate(NULL, kCFNumberIntType, &fourcc);
        const void* keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat};
        const void* values[] = {nw, nh, nb, nf};
        CFDictionaryRef props = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
        t->surface = IOSurfaceCreate(props);
        CFRelease(props);
        CFRelease(nw);
        CFRelease(nh);
        CFRelease(nb);
        CFRelease(nf);
        if (!t->surface)
            return 0;
        glBindTexture(target, t->tex);
        if (CGLTexImageIOSurface2D(gContext, target, GL_RGBA, (GLsizei)w, (GLsizei)h, GL_BGRA,
                                   GL_UNSIGNED_INT_8_8_8_8_REV, t->surface, 0) != kCGLNoError)
            return 0;
    } else {
        glBindTexture(target, t->tex);
        glTexImage2D(target, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, NULL);
    }
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &t->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, t->tex, 0);
    if (depthRb) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRb);
        if (depthFormat == GL_DEPTH24_STENCIL8)
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depthRb);
    }
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

// WebRender's picture-cache tile sequence (see the usage) on the bound tile, mirrored in the model.
static void drawTile(Model* m, int scissored, int prefill)
{
    const unsigned w = m->w, h = m->h, dx0 = w / 8, dy0 = h / 8, dx1 = w - w / 8, dy1 = h - h / 8;
    static const float other[4] = {200, 180, 160, 255}, clear[4] = {64, 64, 64, 255}, red[4] = {255, 0, 0, 255},
                       green[4] = {0, 128, 0, 128}, blue[4] = {0, 0, 128, 128};
    glViewport(0, 0, (GLsizei)w, (GLsizei)h);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    if (scissored && prefill) {
        glClearColor(other[0] / 255.0f, other[1] / 255.0f, other[2] / 255.0f, other[3] / 255.0f);
        glClearDepth(0.0);
        glDepthMask(GL_TRUE);
        glClear(GL_COLOR_BUFFER_BIT | (m->hasDepth ? GL_DEPTH_BUFFER_BIT : 0));
        modelFill(m, 0, 0, w, h, other, 0.0, 1, 1);
    }
    glClearColor(clear[0] / 255.0f, clear[1] / 255.0f, clear[2] / 255.0f, clear[3] / 255.0f);
    glClearDepth(1.0);
    glDepthMask(GL_TRUE);
    if (scissored) {
        glEnable(GL_SCISSOR_TEST);
        glScissor((GLint)dx0, (GLint)dy0, (GLsizei)(dx1 - dx0), (GLsizei)(dy1 - dy0));
    }
    glClear(GL_COLOR_BUFFER_BIT | (m->hasDepth ? GL_DEPTH_BUFFER_BIT : 0));
    glDisable(GL_SCISSOR_TEST);
    if (scissored)
        modelFill(m, dx0, dy0, dx1, dy1, clear, 1.0, 1, 1);
    else
        modelFill(m, 0, 0, w, h, clear, 1.0, 1, 1);
    if (m->hasDepth) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
    }
    // opaque pass
    glDepthMask(GL_TRUE);
    quad(w, h, 0, 0, w / 2, h, 0.6f, red);
    modelQuad(m, 0, 0, w / 2, h, 0.6f, red, 0, 1);
    // alpha pass
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    quad(w, h, 0, h / 2, w, h, 0.4f, green);
    modelQuad(m, 0, h / 2, w, h, 0.4f, green, 1, 0);
    quad(w, h, 0, 0, w, h / 2, 0.8f, blue);
    modelQuad(m, 0, 0, w, h / 2, 0.8f, blue, 1, 0);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
}

static void modelBytes(const Model* m, unsigned char* out)
{
    for (unsigned i = 0; i < m->w * m->h * 4; ++i)
        out[i] = (unsigned char)lround(fmin(255.0, fmax(0.0, m->color[i])));
}

// The IOSurface's BGRA bytes as RGBA rows (row r of the surface = GL row r).
static void surfaceRGBA(IOSurfaceRef s, unsigned w, unsigned h, unsigned char* out)
{
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    const unsigned char* base = IOSurfaceGetBaseAddress(s);
    const size_t bpr = IOSurfaceGetBytesPerRow(s);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const unsigned char* p = base + y * bpr + 4 * x;
            unsigned char* q = out + 4 * (y * w + x);
            q[0] = p[2];
            q[1] = p[1];
            q[2] = p[0];
            q[3] = p[3];
        }
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
}

static int runTile(const char* mode)
{
    char t[8] = {0}, d[8] = {0}, c[8] = {0};
    const char* p = mode + 5;
    if (sscanf(p, "%7[a-z]-%7[a-z0-9]-%7[a-z]", t, d, c) != 3)
        return setupError(mode, "mode");
    const int ios = !strcmp(t, "ios"), scis = !strcmp(c, "scis"), big = strstr(mode, "-big") != NULL,
              shared = strstr(mode, "-shared") != NULL;
    const unsigned w = big ? 1024 : 64, h = big ? 512 : 64;
    GLenum depthFormat = 0;
    if (!strcmp(d, "d24"))
        depthFormat = GL_DEPTH_COMPONENT24;
    else if (!strcmp(d, "d24s8"))
        depthFormat = GL_DEPTH24_STENCIL8;
    else if (!strcmp(d, "d32f"))
        depthFormat = GL_DEPTH_COMPONENT32F;
    GLuint rb = 0;
    if (depthFormat) {
        glGenRenderbuffers(1, &rb);
        glBindRenderbuffer(GL_RENDERBUFFER, rb);
        glRenderbufferStorage(GL_RENDERBUFFER, depthFormat, (GLsizei)w, (GLsizei)h);
    }
    if (!quadProgram(0))
        return setupError(mode, "link");
    Model m = {w, h, calloc(w * h * 4, sizeof(double)), calloc(w * h, sizeof(double)), depthFormat != 0};
    Tile tile, second;
    if (!makeTile(&tile, ios, w, h, rb, depthFormat))
        return setupError(mode, "framebuffer");
    drawTile(&m, scis, 1);
    Tile* checked = &tile;
    if (shared) {
        // The second tile: its colour starts as another known colour, its depth is what the first tile left.
        if (!makeTile(&second, ios, w, h, rb, depthFormat))
            return setupError(mode, "framebuffer2");
        static const float start[4] = {20, 40, 60, 255};
        glClearColor(start[0] / 255.0f, start[1] / 255.0f, start[2] / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        modelFill(&m, 0, 0, w, h, start, 0.0, 1, 0);
        drawTile(&m, scis, 0);
        checked = &second;
    }
    unsigned char* got = calloc(w * h * 4, 1);
    unsigned char* want = calloc(w * h * 4, 1);
    modelBytes(&m, want);
    glFlush();
    char extra[160] = "";
    if (ios) {
        // What CoreAnimation is handed: the surface's bytes after glFlush, then after glFinish.
        surfaceRGBA(checked->surface, w, h, got);
        const Check a = compare(got, want, w, h);
        glFinish();
        surfaceRGBA(checked->surface, w, h, got);
        const Check b = compare(got, want, w, h);
        snprintf(extra, sizeof extra, " cpu=%s cpubad=%u cpufin=%s cpufinbad=%u", a.bad ? "WRONG" : "OK", a.bad,
                 b.bad ? "WRONG" : "OK", b.bad);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, checked->fbo);
    glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, got);
    return finish(mode, compare(got, want, w, h), w, extra);
}

// ------------------------------------------------------------------------------------------------ copies
static unsigned texel(unsigned x, unsigned y, unsigned ch) { return 16u + ((x * 7u + y * 29u + ch * 61u) % 224u); }

static int runCopy(const char* mode)
{
    const int r8 = !strcmp(mode, "copy-r8");
    const GLenum internal = r8 ? GL_R8 : GL_RGBA8, format = r8 ? GL_RED : GL_BGRA,
                 type = r8 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_INT_8_8_8_8_REV;
    const unsigned bpp = r8 ? 1 : 4, S = 40, page = 2048, rowBytes = 256, rowLength = rowBytes / bpp;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    // The texture-cache page: render-target capable, cleared to a known value.
    GLuint cache = 0, cacheFbo = 0;
    glGenTextures(1, &cache);
    glBindTexture(GL_TEXTURE_2D, cache);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)internal, (GLsizei)page, (GLsizei)page, 0, format, type, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenFramebuffers(1, &cacheFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, cacheFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, cache, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return setupError(mode, "cache-framebuffer");
    glViewport(0, 0, (GLsizei)page, (GLsizei)page);
    glClearColor(10 / 255.0f, 20 / 255.0f, 30 / 255.0f, 40 / 255.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    // The staging texture, filled from a pixel-unpack buffer whose rows are 256 bytes.
    GLuint staging = 0, pbo = 0;
    glGenTextures(1, &staging);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, staging);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)internal, 64, 64, 0, format, type, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    unsigned char* bytes = calloc(rowBytes * S, 1);
    for (unsigned y = 0; y < S; ++y)
        for (unsigned x = 0; x < S; ++x)
            for (unsigned ch = 0; ch < bpp; ++ch)
                bytes[y * rowBytes + x * bpp + ch] = (unsigned char)texel(x, y, ch); // BGRA bytes or R
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
    glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)(rowBytes * S), bytes, GL_STREAM_DRAW);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)rowLength);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)S, (GLsizei)S, format, type, NULL);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    // ps_copy: unit-quad vertices, per-instance source and destination rectangles.
    const GLuint copy = link2(
        "#version 410 core\nlayout(location = 0) in vec2 aPosition;\nlayout(location = 1) in vec4 a_src_rect;\n"
        "layout(location = 2) in vec4 a_dst_rect;\nlayout(location = 3) in vec2 a_dst_texture_size;\nout vec2 v_uv;\n"
        "void main() { v_uv = mix(a_src_rect.xy, a_src_rect.zw, aPosition.xy);\n"
        "  vec2 pos = mix(a_dst_rect.xy, a_dst_rect.zw, aPosition.xy);\n"
        "  gl_Position = vec4(pos / a_dst_texture_size * 2.0 - 1.0, 0.0, 1.0); }\n",
        "#version 410 core\nuniform sampler2D sColor0;\nin vec2 v_uv;\nout vec4 oFragColor;\n"
        "void main() { oFragColor = texelFetch(sColor0, ivec2(v_uv), 0); }\n");
    if (!copy)
        return setupError(mode, "link");
    const float unit[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
    // instance: src rect (x0 y0 x1 y1), dst rect, dst size: the left and the right half of the staging block.
    const float inst[2][10] = {{0, 0, 20, 40, 1500, 1700, 1520, 1740, 2048, 2048},
                               {20, 0, 40, 40, 100, 30, 120, 70, 2048, 2048}};
    GLuint vao = 0, vbo[3] = {0};
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(3, vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof unit, unit, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, vbo[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, vbo[2]);
    glBufferData(GL_ARRAY_BUFFER, sizeof inst, inst, GL_STREAM_DRAW);
    for (GLuint a = 1; a <= 3; ++a) {
        glEnableVertexAttribArray(a);
        glVertexAttribDivisor(a, 1);
    }
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 40, (void*)0);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 40, (void*)16);
    glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, 40, (void*)32);
    glBindFramebuffer(GL_FRAMEBUFFER, cacheFbo);
    glViewport(0, 0, (GLsizei)page, (GLsizei)page);
    glUseProgram(copy);
    glUniform1i(glGetUniformLocation(copy, "sColor0"), 0);
    glBindTexture(GL_TEXTURE_2D, staging);
    glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, 2);
    // Sample the page like a glyph: texture() at normalized texel centres, into a 40x40 RGBA8 target.
    GLuint out = 0, outFbo = 0;
    glGenTextures(1, &out);
    glBindTexture(GL_TEXTURE_2D, out);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)S, (GLsizei)S, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &outFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, outFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
    const GLuint sample = link2(
        "#version 410 core\nvoid main() { vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
        "  gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0); }\n",
        "#version 410 core\nuniform sampler2D sColor0;\nout vec4 oColor;\n"
        "void main() { ivec2 p = ivec2(gl_FragCoord.xy);\n"
        "  vec2 at = p.x < 20 ? vec2(1500.0, 1700.0) + vec2(p) : vec2(100.0, 30.0) + vec2(p - ivec2(20, 0));\n"
        "  oColor = texture(sColor0, (at + 0.5) / 2048.0); }\n");
    if (!sample)
        return setupError(mode, "link2");
    glBindVertexArray(0);
    GLuint vao2 = 0;
    glGenVertexArrays(1, &vao2);
    glBindVertexArray(vao2);
    glViewport(0, 0, (GLsizei)S, (GLsizei)S);
    glUseProgram(sample);
    glUniform1i(glGetUniformLocation(sample, "sColor0"), 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, cache);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    unsigned char got[40 * 40 * 4], want[40 * 40 * 4];
    for (unsigned y = 0; y < S; ++y)
        for (unsigned x = 0; x < S; ++x) {
            unsigned char* q = want + 4 * (y * S + x);
            if (r8) {
                q[0] = (unsigned char)texel(x, y, 0);
                q[1] = q[2] = 0;
                q[3] = 255;
            } else { // BGRA bytes b, g, r, a
                q[0] = (unsigned char)texel(x, y, 2);
                q[1] = (unsigned char)texel(x, y, 1);
                q[2] = (unsigned char)texel(x, y, 0);
                q[3] = (unsigned char)texel(x, y, 3);
            }
        }
    glReadPixels(0, 0, (GLsizei)S, (GLsizei)S, GL_RGBA, GL_UNSIGNED_BYTE, got);
    free(bytes);
    return finish(mode, compare(got, want, S, S), S, NULL);
}

// ------------------------------------------------------------------------------------------------ others
static GLuint target64(void)
{
    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 64, 64);
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE ? fbo : 0;
}

static int runDual(const char* mode)
{
    if (!target64())
        return setupError(mode, "framebuffer");
    const GLuint p = link2(
        "#version 410 core\nvoid main() { vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
        "  gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0); }\n",
        "#version 410 core\nlayout(location = 0, index = 0) out vec4 oFragColor;\n"
        "layout(location = 0, index = 1) out vec4 oFragBlend;\n"
        "void main() { oFragColor = vec4(40.0, 80.0, 120.0, 255.0) / 255.0;\n"
        "  oFragBlend = vec4(128.0, 64.0, 192.0, 255.0) / 255.0; }\n");
    if (!p)
        return setupError(mode, "link");
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glClearColor(200 / 255.0f, 100 / 255.0f, 50 / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC1_COLOR, GL_ONE, GL_ONE_MINUS_SRC1_ALPHA);
    glUseProgram(p);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_BLEND);
    const double c0[4] = {40, 80, 120, 255}, c1[4] = {128, 64, 192, 255}, dst[4] = {200, 100, 50, 255};
    unsigned char got[64 * 64 * 4], want[64 * 64 * 4];
    for (unsigned i = 0; i < 64 * 64; ++i)
        for (unsigned ch = 0; ch < 4; ++ch)
            want[4 * i + ch] = (unsigned char)lround(fmin(255.0, c0[ch] + dst[ch] * (1.0 - c1[ch] / 255.0)));
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, got);
    return finish(mode, compare(got, want, 64, 64), 64, NULL);
}

static void floatTexture(GLenum unit, const float* texels, GLsizei width)
{
    GLuint t = 0;
    glGenTextures(1, &t);
    glActiveTexture(unit);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, width, 1, 0, GL_RGBA, GL_FLOAT, texels);
}

static int runIvec4(const char* mode)
{
    if (!target64())
        return setupError(mode, "framebuffer");
    // Quadrant rectangles (clip space) and colours; instance i draws rect (i) in colour (3 - i).
    const float rects[16] = {-1, -1, 0, 0, 0, -1, 1, 0, -1, 0, 0, 1, 0, 0, 1, 1};
    float colours[16];
    for (unsigned i = 0; i < 16; ++i)
        colours[i] = (float)(16 + (i * 37) % 224) / 255.0f;
    floatTexture(GL_TEXTURE1, rects, 4);
    floatTexture(GL_TEXTURE2, colours, 4);
    const GLuint p = link2(
        "#version 410 core\nlayout(location = 0) in vec2 aPosition;\nlayout(location = 1) in ivec4 aData;\n"
        "uniform sampler2D sRects; uniform sampler2D sColours;\nflat out vec4 vColor;\n"
        "void main() { vec4 r = texelFetch(sRects, ivec2(aData.x, 0), 0);\n"
        "  vColor = texelFetch(sColours, ivec2(aData.y, 0), 0);\n"
        "  gl_Position = vec4(mix(r.xy, r.zw, aPosition), 0.0, 1.0); }\n",
        "#version 410 core\nflat in vec4 vColor;\nout vec4 oColor;\nvoid main() { oColor = vColor; }\n");
    if (!p)
        return setupError(mode, "link");
    const float unit[8] = {0, 0, 1, 0, 0, 1, 1, 1};
    const uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
    const int32_t data[16] = {0, 3, 7, 9, 1, 2, 7, 9, 2, 1, 7, 9, 3, 0, 7, 9};
    GLuint vao = 0, vbo[3] = {0};
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(3, vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof unit, unit, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glBindBuffer(GL_ARRAY_BUFFER, vbo[2]);
    glBufferData(GL_ARRAY_BUFFER, sizeof data, data, GL_STREAM_DRAW);
    glEnableVertexAttribArray(1);
    glVertexAttribIPointer(1, 4, GL_INT, 16, NULL);
    glVertexAttribDivisor(1, 1);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, vbo[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "sRects"), 1);
    glUniform1i(glGetUniformLocation(p, "sColours"), 2);
    glClearColor(0.5f, 0.5f, 0.5f, 0.5f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL, 4);
    unsigned char got[64 * 64 * 4], want[64 * 64 * 4];
    for (unsigned y = 0; y < 64; ++y)
        for (unsigned x = 0; x < 64; ++x) {
            const unsigned rect = (y >= 32) * 2 + (x >= 32), colour = 3 - rect;
            for (unsigned ch = 0; ch < 4; ++ch)
                want[4 * (y * 64 + x) + ch] = (unsigned char)(16 + ((colour * 4 + ch) * 37) % 224);
        }
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, got);
    return finish(mode, compare(got, want, 64, 64), 64, NULL);
}

static int runRectSample(const char* mode)
{
    Tile src;
    if (!makeTile(&src, 1, 64, 64, 0, 0))
        return setupError(mode, "surface");
    IOSurfaceLock(src.surface, 0, NULL);
    unsigned char* base = IOSurfaceGetBaseAddress(src.surface);
    const size_t bpr = IOSurfaceGetBytesPerRow(src.surface);
    for (unsigned y = 0; y < 64; ++y)
        for (unsigned x = 0; x < 64; ++x)
            for (unsigned ch = 0; ch < 4; ++ch)
                base[y * bpr + 4 * x + ch] = (unsigned char)texel(x, y, ch); // B, G, R, A
    IOSurfaceUnlock(src.surface, 0, NULL);
    // Re-bind so GL picks up the CPU contents the way an imported external image is bound.
    glBindTexture(GL_TEXTURE_RECTANGLE, src.tex);
    if (CGLTexImageIOSurface2D(gContext, GL_TEXTURE_RECTANGLE, GL_RGBA, 64, 64, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,
                               src.surface, 0) != kCGLNoError)
        return setupError(mode, "bind");
    if (!target64())
        return setupError(mode, "framebuffer");
    const GLuint p = link2(
        "#version 410 core\nvoid main() { vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
        "  gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0); }\n",
        "#version 410 core\nuniform sampler2DRect sColor0;\nout vec4 oColor;\n"
        "void main() { oColor = texture(sColor0, gl_FragCoord.xy); }\n");
    if (!p)
        return setupError(mode, "link");
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glUseProgram(p);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_RECTANGLE, src.tex);
    glUniform1i(glGetUniformLocation(p, "sColor0"), 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    unsigned char got[64 * 64 * 4], want[64 * 64 * 4];
    for (unsigned y = 0; y < 64; ++y)
        for (unsigned x = 0; x < 64; ++x) {
            unsigned char* q = want + 4 * (y * 64 + x);
            q[0] = (unsigned char)texel(x, y, 2);
            q[1] = (unsigned char)texel(x, y, 1);
            q[2] = (unsigned char)texel(x, y, 0);
            q[3] = (unsigned char)texel(x, y, 3);
        }
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, got);
    return finish(mode, compare(got, want, 64, 64), 64, NULL);
}


// ------------------------------------------------------------------------------------------------ sequences
static int runSeq(const char* mode)
{
    if (!target64() || !quadProgram(0))
        return setupError(mode, "setup");
    Model m = {64, 64, calloc(64 * 64 * 4, sizeof(double)), NULL, 0};
    static const float grey[4] = {64, 64, 64, 255}, red[4] = {255, 0, 0, 255}, halfGreen[4] = {0, 128, 0, 128},
                       halfBlue[4] = {0, 0, 128, 128}, green[4] = {0, 255, 0, 255}, blue[4] = {0, 0, 255, 255},
                       none[4] = {0, 0, 0, 0};
    const int opaque = strcmp(mode, "seq-blendon") && strcmp(mode, "seq-always") && strcmp(mode, "seq-sacrifice");
    const float* top = opaque ? green : halfGreen;
    const float* bottom = opaque ? blue : halfBlue;
    const int blending = strcmp(mode, "seq-uniforms") && strcmp(mode, "seq-mask") && strcmp(mode, "seq-prog");
    const int zero = !strcmp(mode, "seq-blendzero");
    glClearColor(grey[0] / 255.0f, grey[1] / 255.0f, grey[2] / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    modelFill(&m, 0, 0, 64, 64, grey, 0.0, 1, 0);
    if (!strcmp(mode, "seq-always")) {
        glEnable(GL_BLEND);
        glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }
    quad(64, 64, 0, 0, 32, 64, 0.5f, red);
    modelQuad(&m, 0, 0, 32, 64, 0.5, red, 0, 0);
    if (blending && strcmp(mode, "seq-always")) {
        glEnable(GL_BLEND);
        if (zero)
            glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, GL_ZERO);
        else
            glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }
    if (!strcmp(mode, "seq-mask"))
        glDepthMask(GL_FALSE);
    if (!strcmp(mode, "seq-sacrifice"))
        quad(64, 64, 0, 0, 64, 64, 0.5f, none);   // premultiplied (0, 0, 0, 0): no change to any pixel
    if (!strcmp(mode, "seq-prog")) {
        if (!quadProgram(1))
            return setupError(mode, "link2");
    }
    quad(64, 64, 0, 32, 64, 64, 0.5f, top);
    modelQuad(&m, 0, 32, 64, 64, 0.5, top, blending && !zero, 0);
    quad(64, 64, 0, 0, 64, 32, 0.5f, bottom);
    modelQuad(&m, 0, 0, 64, 32, 0.5, bottom, blending && !zero, 0);
    glDisable(GL_BLEND);
    unsigned char got[64 * 64 * 4], want[64 * 64 * 4];
    modelBytes(&m, want);
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, got);
    char extra[160];
    const unsigned at[4][2] = {{16, 48}, {48, 48}, {16, 16}, {48, 16}};
    int n = snprintf(extra, sizeof extra, " q=");
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned char* p = got + 4 * (at[i][1] * 64 + at[i][0]);
        n += snprintf(extra + n, sizeof extra - (size_t)n, "%s%u.%u.%u.%u", i ? "/" : "", p[0], p[1], p[2], p[3]);
    }
    return finish(mode, compare(got, want, 64, 64), 64, extra);
}

// ------------------------------------------------------------------------------------------------ clip space
// GL's clip space: a quad at clip z (w = 1) over a GL_DEPTH_COMPONENT32F target cleared to 0.75, GL_ALWAYS,
// glDepthRange(0, 1). GL keeps -1 <= z <= 1 and stores (z + 1) / 2; past that it clips (WebRender draws every
// primitive after the first at a negative z). Each row: drawn or not, and the stored depth.
static int runDepthNdc(const char* mode)
{
    static const float zs[] = {-1.5f, -1.0f, -0.6f, -0.2f, 0.0f, 0.4f, 1.0f, 1.5f};
    GLuint tex = 0, rb = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, 4, 4);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE || !quadProgram(0))
        return setupError(mode, "setup");
    glViewport(0, 0, 4, 4);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);
    glDepthMask(GL_TRUE);
    static const float green[4] = {0, 255, 0, 255};
    // A row is a "pixel" of the check: got / want are (drawn 255 or 0, depth x 255, 0, 255).
    Check c = {0, sizeof zs / sizeof zs[0], sizeof zs / sizeof zs[0], {0}, {0}};
    char extra[256];
    int n = snprintf(extra, sizeof extra, " d=");
    for (unsigned i = 0; i < sizeof zs / sizeof zs[0]; ++i) {
        glClearColor(1, 0, 0, 1);
        glClearDepth(0.75);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        // quad() takes the window depth d and writes clip z = 2d - 1.
        quad(4, 4, 0, 0, 4, 4, (zs[i] + 1.0f) * 0.5f, green);
        unsigned char px[4];
        float depth = 0;
        glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glReadPixels(1, 1, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        const int inside = zs[i] >= -1.0f && zs[i] <= 1.0f;
        const int drawn = px[0] == 0 && px[1] == 255;
        const float want = inside ? (zs[i] + 1.0f) * 0.5f : 0.75f;
        if ((drawn != inside || fabsf(depth - want) > 1e-4f) && !c.bad++) {
            c.first = i;
            const unsigned char got[4] = {drawn ? 255 : 0, (unsigned char)lrintf(depth * 255.0f), 0, 255};
            const unsigned char exp[4] = {inside ? 255 : 0, (unsigned char)lrintf(want * 255.0f), 0, 255};
            memcpy(c.got, got, 4);
            memcpy(c.want, exp, 4);
        }
        n += snprintf(extra + n, sizeof extra - (size_t)n, "%s%s%.3f", i ? "/" : "", drawn ? "" : "x", depth);
    }
    return finish(mode, c, 8, extra);
}

int main(int argc, char** argv)
{
    const size_t n = sizeof kModes / sizeof kModes[0];
    if (argc == 2 && !strcmp(argv[1], "--list")) {
        for (size_t i = 0; i < n; ++i)
            printf("%s\n", kModes[i]);
        return 0;
    }
    int known = 0;
    for (size_t i = 0; argc == 2 && i < n; ++i)
        known |= !strcmp(argv[1], kModes[i]);
    if (!known) {
        fprintf(stderr, "usage: glwr MODE | --list\n");
        return 2;
    }
    const char* mode = argv[1];
    if (!makeContext())
        return setupError(mode, "context");
    if (!strncmp(mode, "tile-", 5))
        return runTile(mode);
    if (!strncmp(mode, "copy-", 5))
        return runCopy(mode);
    if (!strcmp(mode, "dual"))
        return runDual(mode);
    if (!strcmp(mode, "ivec4"))
        return runIvec4(mode);
    if (!strncmp(mode, "seq-", 4))
        return runSeq(mode);
    if (!strcmp(mode, "depth-ndc"))
        return runDepthNdc(mode);
    return runRectSample(mode);
}
