// Offscreen CGL probe for the NativeAdrenoMetal GLCoreIR lane. No GUI, no hardened runtime.
// clang -fobjc-arc gl-sandbox-probe.m -o gl-sandbox-probe -framework Foundation -framework OpenGL -framework Metal
// codesign --sign - gl-sandbox-probe
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#define GL_SILENCE_DEPRECATION 1
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

static int failures;
static int savedStderr = -1;
static int captureWrite = -1;

static void problem(const char *what) {
    fprintf(stderr, "PROBE-FAIL %s (GL error 0x%x)\n", what, glGetError());
    ++failures;
}

static GLuint shader(GLenum kind, const char *text) {
    GLuint object = glCreateShader(kind);
    glShaderSource(object, 1, &text, NULL);
    glCompileShader(object);
    GLint ok = 0;
    glGetShaderiv(object, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096]; GLsizei length = 0;
        glGetShaderInfoLog(object, sizeof log, &length, log);
        fprintf(stderr, "PROBE-FAIL shader compile: %.*s\n", (int)length, log);
        ++failures;
    }
    return object;
}

static GLuint program(const char *fragment) {
    const char *vertex = "#version 120\nattribute vec3 position;\n"
                         "void main(){gl_Position=vec4(position.xy,0.0,1.0);}";
    GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = shader(GL_FRAGMENT_SHADER, fragment);
    GLuint linked = glCreateProgram();
    glAttachShader(linked, vs); glAttachShader(linked, fs);
    glBindAttribLocation(linked, 0, "position");
    glLinkProgram(linked);
    GLint ok = 0; glGetProgramiv(linked, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096]; GLsizei length = 0;
        glGetProgramInfoLog(linked, sizeof log, &length, log);
        fprintf(stderr, "PROBE-FAIL program link: %.*s\n", (int)length, log);
        ++failures;
    }
    glDeleteShader(vs); glDeleteShader(fs);
    return linked;
}

int main(void) {
    @autoreleasepool {
        // Capture refusals even when the caller does not redirect stderr. NMB_LOG_STDERR makes NAM's NBLOG visible here.
        setenv("NMB_LOG_STDERR", "1", 0);
        int captureRead = -1, fds[2];
        savedStderr = dup(STDERR_FILENO);
        if (savedStderr < 0 || pipe(fds)) return 2;
        captureRead = fds[0]; captureWrite = fds[1];
        if (dup2(captureWrite, STDERR_FILENO) < 0) return 2;
        close(captureWrite); captureWrite = -1;

        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        Dl_info image = {};
        const char *nam = "unavailable";
        if (device && dladdr((__bridge const void *)object_getClass(device), &image) && image.dli_fname)
            nam = image.dli_fname;

        CGLPixelFormatAttribute attributes[] = {
            kCGLPFAAccelerated, kCGLPFANoRecovery, kCGLPFAColorSize, 24,
            kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy, 0
        };
        CGLPixelFormatObj format = NULL; GLint count = 0; CGLContextObj context = NULL;
        if (CGLChoosePixelFormat(attributes, &format, &count) != kCGLNoError || !count) problem("pixel format");
        if (CGLCreateContext(format, NULL, &context) != kCGLNoError) problem("context");
        CGLDestroyPixelFormat(format);
        if (CGLSetCurrentContext(context) != kCGLNoError) problem("current context");

        GLuint programs[3] = {
            program("#version 120\nvoid main(){gl_FragColor=vec4(1.0,0.0,0.0,1.0);}"),
            program("#version 120\nvoid main(){gl_FragColor=vec4(0.0,1.0,0.0,1.0);}"),
            program("#version 120\nvoid main(){gl_FragColor=vec4(0.0,0.0,1.0,1.0);}")
        };
        GLuint texture = 0, fbo = 0;
        glGenTextures(1, &texture); glBindTexture(GL_TEXTURE_2D, texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) problem("incomplete FBO");
        glViewport(0, 0, 2, 2); glDisable(GL_BLEND); glDisable(GL_DITHER);
        const GLfloat floating[] = {-1,-1,0, 1,-1,0, 1,1,0, -1,-1,0, 1,1,0, -1,1,0};
        const GLint integers[] = {-1,-1,0, 1,-1,0, 1,1,0, -1,-1,0, 1,1,0, -1,1,0};
        const GLubyte expected[3][4] = {{255,0,0,255}, {0,255,0,255}, {0,0,255,255}};
        for (unsigned i = 0; i < 3; ++i) {
            glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT); glUseProgram(programs[i]);
            glEnableVertexAttribArray(0);
            // The third program's renderer description says int3 while its AIR metadata says float3.
            glVertexAttribPointer(0, 3, i == 2 ? GL_INT : GL_FLOAT, GL_FALSE, 0,
                                  i == 2 ? (const void *)integers : (const void *)floating);
            glDrawArrays(GL_TRIANGLES, 0, 6);
            GLubyte pixels[4][4] = {};
            glReadPixels(0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            for (unsigned p = 0; p < 4; ++p)
                if (memcmp(pixels[p], expected[i], 4)) { problem("pixel mismatch"); break; }
            glDisableVertexAttribArray(0);
        }
        glUseProgram(0); glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo); glDeleteTextures(1, &texture);
        for (unsigned i = 0; i < 3; ++i) glDeleteProgram(programs[i]);
        CGLSetCurrentContext(NULL); CGLDestroyContext(context);

        fflush(stderr);
        dup2(savedStderr, STDERR_FILENO);
        char log[65536]; ssize_t used = 0, got;
        while (used < (ssize_t)sizeof log && (got = read(captureRead, log + used, sizeof log - used)) > 0) used += got;
        close(captureRead); close(savedStderr);
        int refusals = 0;
        const char refusal[] = "GLCoreIR refused";
        for (ssize_t i = 0; i + (ssize_t)(sizeof refusal - 1) <= used; ++i)
            if (!memcmp(log + i, refusal, sizeof refusal - 1)) ++refusals;
        if (used) fwrite(log, 1, used, stderr);
        printf("PROBE nam=%s programs=3 pixels=%s refusals-seen-on-stderr=%d\n",
               nam, failures ? "FAIL" : "PASS", refusals);
        return failures ? 1 : 0;
    }
}
