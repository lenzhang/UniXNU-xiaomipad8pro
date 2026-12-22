// Part B of the bundle host case dm-97 (cases/97-gl-on-direct.inc): Apple's OpenGL renderer draws on the
// Direct device. Requires the host transport's GL hand-off (DirectBundleInterposer.cpp: MTLCopyAllDevices and
// the IOAccelerator enumeration) and this Mac's OpenGL stack.
// glGenerateMipmapEXT is EXT_framebuffer_object's entry point, which the legacy headers do not declare.
extern "C" void glGenerateMipmapEXT(GLenum target);

static void dm97GLFrames(id<MTLDevice> device)
{
    auto handDevice = symbol<decltype(&::piano_phase3_host_gl_device)>("piano_phase3_host_gl_device");
    auto handed = symbol<decltype(&::piano_phase3_host_gl_device_handed)>("piano_phase3_host_gl_device_handed");
    require(handDevice && handed, "dm97 the host transport lacks the GL device hand-off");
    handDevice((__bridge void*)device);
    // The host's accelerator is not the one the registry ID of a Metal device names: pick the first device,
    // as the renderer's own override does for a developer's index.
    setenv("GLR_OVERRIDE_MTL_INDEX", "0", 1);
    const auto before = readStats();
    unsigned frames = 0;

    @autoreleasepool {
        const CGLPixelFormatAttribute attributes[] = {kCGLPFAAccelerated, kCGLPFANoRecovery, kCGLPFAColorSize,
                                                      (CGLPixelFormatAttribute)24, kCGLPFAOpenGLProfile,
                                                      (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
                                                      (CGLPixelFormatAttribute)0};
        CGLPixelFormatObj format = nullptr;
        GLint count = 0;
        const CGLError chosen = CGLChoosePixelFormat(attributes, &format, &count);
        char chosenText[96];
        snprintf(chosenText, sizeof chosenText, "dm97 pixel format: CGL error %d, %d format(s)", chosen, count);
        require(chosen == kCGLNoError && count > 0, chosenText);
        CGLContextObj context = nullptr;
        require(CGLCreateContext(format, nullptr, &context) == kCGLNoError && context, "dm97 context");
        CGLDestroyPixelFormat(format);
        CGLSetCurrentContext(context);

        GLuint target = 0, framebuffer = 0, texture = 0, buffer = 0;
        glGenTextures(1, &target);
        glBindTexture(GL_TEXTURE_2D, target);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
        require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "dm97 complete framebuffer");
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        GLubyte pixels[64][4];
        for (unsigned i = 0; i < 64; ++i) {
            pixels[i][0] = (GLubyte)((i % 16) * 16);
            pixels[i][1] = 200;
            pixels[i][2] = 64;
            pixels[i][3] = 255;
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        static const GLfloat identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        // A full-screen triangle: position (vec3), colour and texture coordinates (vec4), per vertex.
        static const GLfloat vertices[] = {-1, -1, 0, 1, 0, 0, 1, 0, 0, 1, 3, -1, 0, 0, 1, 0, 1, 1, 0,
                                           -1, 3, 0, 0, 0, 1, 1, 0.5f, 0.5f};
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);

        const GLuint linked = dm97Fixture::program();
        glViewport(0, 0, 8, 8);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(linked);
        glUniformMatrix4fv(glGetUniformLocation(linked, "mvp"), 1, GL_FALSE, identity);
        glUniform1i(glGetUniformLocation(linked, "tex"), 0);
        glUniform4f(glGetUniformLocation(linked, "tint"), 0.5f, 1.0f, 0.25f, 1.0f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        for (GLuint slot = 0; slot < 2; ++slot) {
            glEnableVertexAttribArray(slot);
            glVertexAttribPointer(slot, slot == 0 ? 3 : 4, GL_FLOAT, GL_FALSE, 7 * sizeof(GLfloat),
                                  reinterpret_cast<const void*>(uintptr_t(slot) * 3 * sizeof(GLfloat)));
        }
        // Four draws in two frames: the first makes the renderer's shader records and pipelines, the second
        // reuses them through another pipeline state; then two more through generated mipmaps.
        for (unsigned frame = 0; frame < 2; ++frame) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glDisable(GL_BLEND);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            require(glGetError() == GL_NO_ERROR, "dm97 a GL frame raised an error");
            ++frames;
        }

        // A mip chain made by the driver, then sampled through it. Apple's renderer asks its texture
        // canGenerateMipmapLevels and, on a yes, takes a path that asserts when its own test fails: with the
        // answer the Direct device used to give (yes for a mipmapped, uncompressed texture) this call ended the
        // process. Apple's device answers no for every texture measured, and then the renderer generates the
        // levels through the blit encoder.
        GLuint mipmapped = 0;
        glGenTextures(1, &mipmapped);
        glBindTexture(GL_TEXTURE_2D, mipmapped);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        glGenerateMipmapEXT(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        for (unsigned frame = 0; frame < 2; ++frame) {
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFinish();
            require(glGetError() == GL_NO_ERROR, "dm97 a frame through generated mipmaps raised a GL error");
            ++frames;
        }
        glDeleteTextures(1, &mipmapped);

        glUseProgram(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glDeleteBuffers(1, &buffer);
        glDeleteProgram(linked);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &texture);
        glDeleteTextures(1, &target);
        CGLSetCurrentContext(nullptr);
        CGLDestroyContext(context);
    }
    require(handed() > 0, "dm97 the GL renderer did not take the Direct device");
    const auto after = readStats();
    printf("dm97 OpenGL on the Direct device: %u frame(s) drawn without a GL error, device handed %u time(s), "
           "%u render submission(s), %u draw(s)\n", frames, handed(), after.renders - before.renders,
           after.draws - before.draws);
    // The engine of the library under test takes a viewport with a negative height (GL's lower-left origin)
    // since DirectRopStatePm4's signed-dimension change; a library from before it refuses the first draw, which
    // the driver script reads in the log ("viewport height is negative").
    require(after.renders > before.renders && after.draws > before.draws,
            "dm97 the GL frames did not reach the Direct device as render passes with draws");
}
