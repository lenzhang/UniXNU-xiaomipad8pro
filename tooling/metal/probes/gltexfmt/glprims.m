/* SPDX-License-Identifier: MIT */
// glprims: GL point, line and triangle coverage through Apple's OpenGL-on-Metal renderer (W-093).
// Usage: glprims MODE | glprims --list
//   p1      16 points, gl_PointSize 1.0 (GL_PROGRAM_POINT_SIZE), one pixel each
//   p4      16 points, gl_PointSize 4.0, each a 4 x 4 block: the whole target
//   pnone   16 points, no gl_PointSize write, GL_PROGRAM_POINT_SIZE off (glPointSize's 1.0)
//   pedge   4 points of size 4 a quarter pixel inside the viewport's corners: the scissor keeps 2 x 2 each
//   lines   GL_LINES: 4 rows across the target, each one pixel high
//   strip   GL_LINE_STRIP: the same 4 rows, each a strip of two segments
//   tri     one triangle over the target (the known positive)
// Rows of the Mesa raster audit (W-136):
//   pfixed4 16 points, no gl_PointSize write, GL_PROGRAM_POINT_SIZE off, glPointSize(4): 4 x 4 blocks (the fixed
//           size Apple's renderer hands a device through the encoder's setPointSize: when it has one)
//   lfrac   GL_LINES: 4 rows at y = 2.1, 6.3, 10.7, 14.9: a one-pixel line covers the centre 0.4 away, a
//           half-width line does not
//   rdiscard GL_RASTERIZER_DISCARD around the triangle: nothing drawn, no GL error (the renderer's pipeline
//           then has rasterizationEnabled NO)
//   xfb     transform feedback of 16 points under GL_RASTERIZER_DISCARD: the buffer holds 2i+1, nothing drawn
// A 16 x 16 RGBA8 target cleared to 0.5 grey; every primitive draws opaque red. The expected
// coverage is exact: points cover each pixel whose centre lies in their square, every line row is
// a pixel row whose centres the line crosses (its ends lie outside the viewport), no ties.
// Output: glprims mode=M red=N want=N wrong=N result=OK|WRONG|ERROR gl=0x.... renderer="..."
// Exit status: 0 OK, 1 WRONG, 2 setup error.
#define GL_SILENCE_DEPRECATION 1
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#include <stdio.h>
#include <string.h>

enum { kSide = 16, kPixels = kSide * kSide, kMaxVertices = 16 };

static const char* const kModes[] = {"p1", "p4", "pnone", "pedge", "lines", "strip", "tri",
                                     "pfixed4", "lfrac", "rdiscard", "xfb"};

static CGLContextObj makeContext(void)
{
    CGLPixelFormatAttribute a[] = {kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
                                   kCGLPFAAccelerated, kCGLPFANoRecovery, (CGLPixelFormatAttribute)0};
    CGLPixelFormatObj pf = NULL;
    GLint screens = 0;
    if (CGLChoosePixelFormat(a, &pf, &screens) != kCGLNoError || !pf)
        return NULL;
    CGLContextObj c = NULL;
    if (CGLCreateContext(pf, NULL, &c) != kCGLNoError)
        c = NULL;
    CGLDestroyPixelFormat(pf);
    if (c)
        CGLSetCurrentContext(c);
    return c;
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
        fprintf(stderr, "glprims: compile: %s\n", log);
        return 0;
    }
    return s;
}

static GLuint linkProgram(const char* vs, const char* fs, const char* captured)
{
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f)
        return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glBindFragDataLocation(p, 0, "oColor");
    if (captured)
        glTransformFeedbackVaryings(p, 1, &captured, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    return ok ? p : 0;
}

static const char* kVsSized = "#version 410 core\nin vec2 aPos;\nuniform float uSize;\n"
                              "void main() { gl_Position = vec4(aPos, 0.0, 1.0); gl_PointSize = uSize; }\n";
static const char* kVsPlain = "#version 410 core\nin vec2 aPos;\n"
                              "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";
static const char* kVsCapture = "#version 410 core\nin vec2 aPos;\nout float vCaptured;\n"
                                "void main() { gl_Position = vec4(aPos, 0.0, 1.0); vCaptured = aPos.x * 2.0 + 1.0; }\n";
static const char* kFsRed = "#version 410 core\nout vec4 oColor;\nvoid main() { oColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";

// Window coordinates (pixels, y up as GL's window space) to clip space.
static void put(GLfloat* xy, unsigned i, double x, double y)
{
    xy[2 * i] = (GLfloat)(x / kSide * 2.0 - 1.0);
    xy[2 * i + 1] = (GLfloat)(y / kSide * 2.0 - 1.0);
}

static int known(const char* mode)
{
    for (unsigned i = 0; i < sizeof kModes / sizeof kModes[0]; ++i)
        if (!strcmp(mode, kModes[i]))
            return 1;
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 2 && !strcmp(argv[1], "--list")) {
        for (unsigned i = 0; i < sizeof kModes / sizeof kModes[0]; ++i)
            printf("%s\n", kModes[i]);
        return 0;
    }
    if (argc != 2 || !known(argv[1])) {
        fprintf(stderr, "usage: glprims p1|p4|pnone|pedge|lines|strip|tri|pfixed4|lfrac|rdiscard|xfb | --list\n");
        return 2;
    }
    const char* mode = argv[1];
    if (!makeContext()) {
        printf("glprims mode=%s result=ERROR step=context\n", mode);
        return 2;
    }

    // Geometry and the exact expected coverage (want[y][x], y up as glReadPixels returns rows).
    GLfloat xy[2 * kMaxVertices];
    unsigned count = 0;
    unsigned char want[kSide][kSide];
    memset(want, 0, sizeof want);
    float size = 1.0f;
    const int points = mode[0] == 'p';
    const int capture = !strcmp(mode, "xfb");
    if (!strcmp(mode, "p1") || !strcmp(mode, "pnone") || !strcmp(mode, "p4") || !strcmp(mode, "pfixed4")) {
        const int big = !strcmp(mode, "p4") || !strcmp(mode, "pfixed4");
        size = big ? 4.0f : 1.0f;
        for (unsigned j = 0; j < 4; ++j)
            for (unsigned i = 0; i < 4; ++i) {
                // Size 1: centre on pixel (4i + 2, 4j + 2). Size 4: centre on the block's middle.
                put(xy, count++, 4.0 * i + (big ? 2.0 : 2.5), 4.0 * j + (big ? 2.0 : 2.5));
                for (unsigned y = 0; y < 4; ++y)
                    for (unsigned x = 0; x < 4; ++x)
                        if (big || (x == 2 && y == 2))
                            want[4 * j + y][4 * i + x] = 1;
            }
    } else if (!strcmp(mode, "pedge")) {
        size = 4.0f;
        const double c[2] = {0.25, kSide - 0.25};
        for (unsigned j = 0; j < 2; ++j)
            for (unsigned i = 0; i < 2; ++i) {
                put(xy, count++, c[i], c[j]);
                // The square [c - 2, c + 2) holds the centres of pixels 0..1 or 14..15 of each axis.
                for (unsigned y = 0; y < 2; ++y)
                    for (unsigned x = 0; x < 2; ++x)
                        want[j ? kSide - 2 + y : y][i ? kSide - 2 + x : x] = 1;
            }
    } else if (!strcmp(mode, "lfrac")) {
        const double at[4] = {2.1, 6.3, 10.7, 14.9};
        for (unsigned j = 0; j < 4; ++j) {
            put(xy, count++, -1.0, at[j]);
            put(xy, count++, kSide + 1.0, at[j]);
            for (unsigned x = 0; x < kSide; ++x)
                want[(unsigned)at[j]][x] = 1;
        }
    } else if (capture) {   // 16 points whose x is i in clip space units; nothing is drawn
        for (unsigned i = 0; i < kMaxVertices; ++i) {
            xy[2 * i] = (GLfloat)i;
            xy[2 * i + 1] = 0.0f;
        }
        count = kMaxVertices;
    } else if (!strcmp(mode, "lines") || !strcmp(mode, "strip")) {
        const int strip = !strcmp(mode, "strip");
        for (unsigned j = 0; j < 4; ++j) {
            const double y = 4.0 * j + 2.5;   // the centres of pixel row 4j + 2
            put(xy, count++, -1.0, y);
            if (strip)
                put(xy, count++, 8.25, y);
            put(xy, count++, kSide + 1.0, y);
            for (unsigned x = 0; x < kSide; ++x)
                want[4 * j + 2][x] = 1;
        }
    } else {   // tri and rdiscard: one triangle with the whole target inside it
        put(xy, count++, -kSide, -kSide);
        put(xy, count++, 3.0 * kSide, -kSide);
        put(xy, count++, -kSide, 3.0 * kSide);
        memset(want, strcmp(mode, "rdiscard") ? 1 : 0, sizeof want);
    }

    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kSide, kSide, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        printf("glprims mode=%s result=ERROR step=framebuffer\n", mode);
        return 2;
    }
    const int sized = points && strcmp(mode, "pnone") && strcmp(mode, "pfixed4");
    GLuint program = linkProgram(capture ? kVsCapture : sized ? kVsSized : kVsPlain, kFsRed,
                                 capture ? "vCaptured" : NULL);
    if (!program) {
        printf("glprims mode=%s result=ERROR step=link\n", mode);
        return 2;
    }
    glUseProgram(program);
    if (sized) {
        glUniform1f(glGetUniformLocation(program, "uSize"), size);
        glEnable(GL_PROGRAM_POINT_SIZE);
    } else if (!strcmp(mode, "pfixed4")) {
        glDisable(GL_PROGRAM_POINT_SIZE);
        glPointSize(size);
    }
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(count * 2 * sizeof(GLfloat)), xy, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glViewport(0, 0, kSide, kSide);
    glClearColor(0.5f, 0.5f, 0.5f, 0.5f);
    glClear(GL_COLOR_BUFFER_BIT);
    GLuint feedback = 0;
    if (capture) {
        GLfloat poison[kMaxVertices];
        for (unsigned i = 0; i < kMaxVertices; ++i)
            poison[i] = -7.0f;
        glGenBuffers(1, &feedback);
        glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, feedback);
        glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof poison, poison, GL_STATIC_READ);
        glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, feedback);
    }
    if (capture || !strcmp(mode, "rdiscard"))
        glEnable(GL_RASTERIZER_DISCARD);
    if (capture) {
        glBeginTransformFeedback(GL_POINTS);
        glDrawArrays(GL_POINTS, 0, (GLsizei)count);
        glEndTransformFeedback();
    } else if (points)
        glDrawArrays(GL_POINTS, 0, (GLsizei)count);
    else if (!strcmp(mode, "lines") || !strcmp(mode, "lfrac"))
        glDrawArrays(GL_LINES, 0, (GLsizei)count);
    else if (!strcmp(mode, "strip"))
        for (unsigned j = 0; j < 4; ++j)
            glDrawArrays(GL_LINE_STRIP, (GLint)(3 * j), 3);
    else
        glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisable(GL_RASTERIZER_DISCARD);
    if (capture || !strcmp(mode, "rdiscard")) {
        // End on a rasterizing draw that writes no pixel. A library that never writes
        // VPC_RAST_STREAM_CNTL (the installed one, beside a candidate on the same GPU) inherits
        // the register from the last submission: ending on the discarding draw would leave
        // DISCARD set and every later draw of such a process (the window server's) would draw nothing.
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glDrawArrays(capture ? GL_POINTS : GL_TRIANGLES, 0, capture ? (GLsizei)count : 3);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    unsigned captured = 0;
    if (capture) {
        GLfloat back[kMaxVertices];
        memset(back, 0, sizeof back);
        glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof back, back);
        for (unsigned i = 0; i < kMaxVertices; ++i)
            captured += back[i] == (GLfloat)(2 * i + 1);
    }

    unsigned char out[kPixels * 4];
    memset(out, 0x7f, sizeof out);
    glReadPixels(0, 0, kSide, kSide, GL_RGBA, GL_UNSIGNED_BYTE, out);
    const GLenum err = glGetError();
    unsigned red = 0, wanted = 0, wrong = 0, firstWrong = kPixels;
    for (unsigned p = 0; p < kPixels; ++p) {
        const unsigned char* px = out + 4 * p;
        const int isRed = px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255;
        const int isClear = px[0] == 128 && px[1] == 128 && px[2] == 128 && px[3] == 128;
        const int expect = want[p / kSide][p % kSide];
        red += (unsigned)isRed;
        wanted += (unsigned)expect;
        if (expect ? !isRed : !isClear) {
            if (!wrong)
                firstWrong = p;
            ++wrong;
        }
    }
    const char* r = (const char*)glGetString(GL_RENDERER);
    if (capture && captured != kMaxVertices)
        ++wrong;
    printf("glprims mode=%s red=%u want=%u wrong=%u", mode, red, wanted, wrong);
    if (capture)
        printf(" captured=%u/%u", captured, (unsigned)kMaxVertices);
    printf(" result=%s", err ? "ERROR" : wrong ? "WRONG" : "OK");
    if (wrong && firstWrong < kPixels)
        printf(" first=%u,%u got=%u,%u,%u,%u", firstWrong % kSide, firstWrong / kSide, out[4 * firstWrong],
               out[4 * firstWrong + 1], out[4 * firstWrong + 2], out[4 * firstWrong + 3]);
    printf(" gl=0x%04x renderer=\"%s\"\n", (unsigned)err, r ? r : "?");
    CGLSetCurrentContext(NULL);
    return err ? 2 : wrong ? 1 : 0;
}
