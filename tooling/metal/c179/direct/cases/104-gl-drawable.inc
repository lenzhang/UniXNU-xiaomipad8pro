/* SPDX-License-Identifier: MIT */

// Windowed OpenGL: the GL drawable of the Direct device (DirectGLDrawable.inc).
//   A. The calls AppleMetalOpenGLRenderer makes on a window, in its order (GLRDrawable::attachDrawable,
//      updateDrawableDepth, the attachment lookups; RCA-chess-blank.md section 7), against the kernel's GL
//      surface client as the host transport fakes it (type 0, Query 20 / Register 21 / Unregister 22): the
//      window size comes from the kernel, two IOSurfaces back GL_BACK (0) and GL_FRONT (1), the renderer's
//      CFRelease of every lookup is balanced, the pair is registered for the window's surface and unregistered
//      when the drawable lets it go. Before this the device answered nil and a windowed context had no surface
//      (Chess on pad1, Step 78: newGLDrawable nil twice, zero command buffers, a white board).
//   B. The present copy on the Direct device: Apple's renderer draws a GL frame into the drawable's GL_FRONT
//      IOSurface and copies it the way AppKit's -[NSIOAccelSurface frontBuffer] does (a rectangle texture of that
//      surface, a client-array quad, fixed function, glFlushRenderAPPLE) into a second IOSurface.
#define GL_SILENCE_DEPRECATION 1
#import <OpenGL/OpenGL.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/gl.h>
#import <OpenGL/glext.h>

namespace dm104Fixture {

using SetSurface = int (*)(id, SEL, uint32_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                           uint32_t, uint32_t);
using Lookup = IOSurfaceRef (*)(id, SEL, uint64_t);
using Word = uint32_t (*)(id, SEL);
using SurfaceMode = int (*)(id, SEL, uint64_t*, uint32_t*, uint32_t*, uint32_t);

SEL setSurfaceSel()
{
    return sel_registerName(
        "setDrawableSurface:mode:colorDepthMode:face:level:volatile:fixedSource:scaleOptions:scaledWidth:scaledHeight:");
}

int bind(id drawable, uint32_t sid, uint64_t mode, uint32_t depth, uint32_t fixed = 0, uint32_t scaledWidth = 0,
         uint32_t scaledHeight = 0)
{
    // GLRDrawable::attachDrawable sets the swap rectangle and interval first, then binds with face 0, level 0.
    ((int (*)(id, SEL, uint32_t, uint32_t, uint32_t, uint32_t))objc_msgSend)(
        drawable, sel_registerName("setSwapRectX:y:w:h:"), 0, 0, 0, 0);
    ((int (*)(id, SEL, int32_t, int32_t))objc_msgSend)(drawable, sel_registerName("setSwapInterval:limit:"), 1, 0);
    return ((SetSurface)objc_msgSend)(drawable, setSurfaceSel(), sid, mode, depth, 0, 0, 0, fixed, 0, scaledWidth,
                                      scaledHeight);
}

uint32_t word(id drawable, const char* name)
{
    return ((Word)objc_msgSend)(drawable, sel_registerName(name));
}

// The renderer owns the answer: it CFReleases every non-NULL lookup.
IOSurfaceRef lookup(id drawable, uint64_t index)
{
    return ((Lookup)objc_msgSend)(drawable, sel_registerName("lookupIOSurfaceAtIndex:"), index);
}

struct Pair {
    uint32_t ids[2] = {};
    uint32_t width = 0, height = 0, format = 0;
    size_t row = 0, bytes = 0;
};

Pair pair(id drawable, const char* what)
{
    Pair result;
    IOSurfaceRef surfaces[2] = {lookup(drawable, 0), lookup(drawable, 1)};
    require(surfaces[0] && surfaces[1] && surfaces[0] != surfaces[1], what);
    for (unsigned i = 0; i < 2; ++i)
        result.ids[i] = IOSurfaceGetID(surfaces[i]);
    result.width = uint32_t(IOSurfaceGetWidth(surfaces[0]));
    result.height = uint32_t(IOSurfaceGetHeight(surfaces[0]));
    result.format = IOSurfaceGetPixelFormat(surfaces[0]);
    result.row = IOSurfaceGetBytesPerRow(surfaces[0]);
    result.bytes = IOSurfaceGetAllocSize(surfaces[0]);
    require(IOSurfaceGetWidth(surfaces[1]) == result.width && IOSurfaceGetHeight(surfaces[1]) == result.height &&
                IOSurfaceGetPixelFormat(surfaces[1]) == result.format,
            "dm104 GL_BACK and GL_FRONT differ in shape");
    for (IOSurfaceRef surface : surfaces)
        CFRelease(surface);
    return result;
}

DirectHostGLBrokerStats broker(uint32_t sid, uint32_t ids[2] = nullptr, uint64_t* generation = nullptr,
                               bool* inUse = nullptr)
{
    static const auto read = symbol<decltype(&::piano_phase3_host_gl_broker)>("piano_phase3_host_gl_broker");
    DirectHostGLBrokerStats totals;
    read(sid, ids, generation, inUse, &totals);
    return totals;
}

} // namespace dm104Fixture

static void dm104Contract(id<MTLDevice> device)
{
    using namespace dm104Fixture;
    const auto windowBind = symbol<decltype(&::piano_phase3_host_gl_bind)>("piano_phase3_host_gl_bind");
    const SEL surfaceModeSel = sel_registerName("getSurfaceMode:width:height:forId:");
    require(class_getInstanceMethod(object_getClass(device), surfaceModeSel) != nullptr,
            "dm104 the device has no getSurfaceMode:width:height:forId:");
    auto surfaceMode = [&](uint32_t sid, uint64_t& mode, uint32_t& width, uint32_t& height) {
        mode = 0;
        width = height = 0;
        return ((SurfaceMode)objc_msgSend)(device, surfaceModeSel, &mode, &width, &height, sid);
    };
    constexpr uint32_t window = 0x301, other = 0x302, loose = 0x303;
    constexpr uint64_t windowMode = 0x4000; // what the renderer passes for a window (its 0x4000 conversion bit)

    @autoreleasepool {
        id drawable = [(id<DM104GLDevice>)device newGLDrawable];
        require(drawable != nil, "dm104 newGLDrawable answered nil");
        for (const char* name : {"setDrawableSurface:mode:colorDepthMode:face:level:volatile:fixedSource:scaleOptions:"
                                 "scaledWidth:scaledHeight:",
                                 "lookupIOSurfaceAtIndex:", "width", "height", "surfaceWidth", "surfaceHeight",
                                 "clearDrawable", "setSwapRectX:y:w:h:", "setSwapInterval:limit:"})
            require(class_getInstanceMethod(object_getClass(drawable), sel_registerName(name)) != nullptr, name);

        // A surface SkyLight has not bound in this task: no size from anywhere, so no bind (and nothing registered).
        uint64_t mode = 0;
        uint32_t width = 0, height = 0;
        require(surfaceMode(window, mode, width, height) == kIOReturnNotFound,
                "dm104 getSurfaceMode found a surface nobody bound");
        require(bind(drawable, window, windowMode, 4) != 0, "dm104 an unbound window surface bound without a size");
        require(!lookup(drawable, 0) && word(drawable, "width") == 0, "dm104 a refused bind left surfaces behind");

        // SkyLight binds the window (SetIDMode 0x4004: 8888 colour, SetShape 640x400).
        windowBind(window, 640, 400, 0x4004);
        require(surfaceMode(window, mode, width, height) == kIOReturnSuccess && width == 640 && height == 400 &&
                    (mode & 0xf) == 4,
                "dm104 getSurfaceMode did not answer the bound window's depth and size");
        const auto before = broker(window);
        require(bind(drawable, window, windowMode, 4) == 0, "dm104 the window bind failed");
        require(word(drawable, "width") == 640 && word(drawable, "height") == 400 &&
                    word(drawable, "surfaceWidth") == 640 && word(drawable, "surfaceHeight") == 400,
                "dm104 the drawable's size is not the window's");
        Pair first = pair(drawable, "dm104 the bound drawable has no GL_BACK/GL_FRONT pair");
        require(first.width == 640 && first.height == 400 && first.format == 'BGRA' && first.row % 256 == 0 &&
                    first.row >= 640 * 4 && first.bytes >= first.row * 400,
                "dm104 the window pair is not 640x400 BGRA with 256-byte rows");
        require(!lookup(drawable, 2), "dm104 lookupIOSurfaceAtIndex:2 answered a surface");
        uint32_t ids[2] = {};
        uint64_t generation = 0;
        bool inUse = true;
        auto after = broker(window, ids, &generation, &inUse);
        require(after.opens == 1 && after.registers == before.registers + 1 && generation && ids[0] == first.ids[0] &&
                    ids[1] == first.ids[1],
                "dm104 the pair was not registered for the window's surface");
        require(!inUse, "dm104 the broker's send rights count as a use of the surfaces");
        // The renderer released its lookups; the drawable still owns its pair.
        Pair again = pair(drawable, "dm104 the pair did not survive the renderer's CFRelease of its lookups");
        require(again.ids[0] == first.ids[0] && again.ids[1] == first.ids[1], "dm104 a lookup changed the pair");

        // The same bind again (each attach repeats it): the same pair, no second registration.
        require(bind(drawable, window, windowMode, 4) == 0, "dm104 a repeated bind failed");
        require(broker(window).registers == after.registers, "dm104 a repeated bind registered again");
        require(pair(drawable, "dm104 repeated bind").ids[0] == first.ids[0], "dm104 a repeated bind replaced the pair");

        // The window is resized: a new pair of the new size, registered again.
        windowBind(window, 800, 500, 0x4004);
        require(bind(drawable, window, windowMode, 4) == 0, "dm104 the resized bind failed");
        Pair resized = pair(drawable, "dm104 resized");
        require(resized.width == 800 && resized.height == 500 && resized.ids[0] != first.ids[0] &&
                    broker(window, ids).registers == after.registers + 1 && ids[0] == resized.ids[0],
                "dm104 a resize did not make and register an 800x500 pair");

        // A fixed source size: the backing has that size, the window keeps its own.
        require(bind(drawable, window, windowMode, 4, 1, 320, 200) == 0, "dm104 the fixed-source bind failed");
        require(word(drawable, "width") == 320 && word(drawable, "height") == 200 &&
                    word(drawable, "surfaceWidth") == 800 && word(drawable, "surfaceHeight") == 500,
                "dm104 a fixed source size did not size the backing only");

        // The renderer's other colour depths (0xb/0xc half float, 0xd float).
        require(bind(drawable, window, windowMode, 0xb) == 0 && pair(drawable, "dm104 half").format == 'RGhA',
                "dm104 colour depth 0xb is not a half-float pair");
        require(bind(drawable, window, windowMode, 0xd) == 0 && pair(drawable, "dm104 float").format == 'RGfA',
                "dm104 colour depth 0xd is not a float pair");
        require(bind(drawable, window, windowMode, 4) == 0 && pair(drawable, "dm104 8888").format == 'BGRA',
                "dm104 colour depth 4 is not BGRA");

        // A surface with no kernel record but a size from the renderer (an explicit scaled size) still binds,
        // and nothing is registered for it.
        const auto unregistered = broker(loose);
        require(bind(drawable, loose, windowMode, 4, 0, 256, 128) == 0 && word(drawable, "width") == 256,
                "dm104 a scaled size without a kernel record did not bind");
        require(broker(loose).registers == unregistered.registers, "dm104 an unbound surface was registered");

        // Another window: the old window's registration goes with the switch.
        windowBind(other, 300, 200, 0x4004);
        require(bind(drawable, window, windowMode, 4) == 0, "dm104 rebind to the window");
        const auto switching = broker(window, nullptr, &generation);
        require(generation, "dm104 the window has no registration before the switch");
        require(bind(drawable, other, windowMode, 4) == 0 && word(drawable, "width") == 300, "dm104 the switch failed");
        broker(window, nullptr, &generation);
        require(broker(other).removed == switching.removed + 1 && !generation,
                "dm104 switching windows left the old window registered");

        // clearDrawable and a bind of surface 0 drop the pair and its registration.
        const auto clearing = broker(other);
        require(((int (*)(id, SEL))objc_msgSend)(drawable, sel_registerName("clearDrawable")) == 0,
                "dm104 clearDrawable failed");
        require(!lookup(drawable, 0) && !lookup(drawable, 1) && word(drawable, "width") == 0 &&
                    broker(other).removed == clearing.removed + 1,
                "dm104 clearDrawable kept its pair or registration");
        require(bind(drawable, window, windowMode, 4) == 0, "dm104 rebind after clear");
        require(bind(drawable, 0, 0, 0) == 0 && !lookup(drawable, 0), "dm104 binding surface 0 did not clear");

        // A drawable let go while bound unregisters its pair.
        require(bind(drawable, window, windowMode, 4) == 0, "dm104 rebind before release");
        const auto releasing = broker(window);
        drawable = nil;
        require(broker(window, nullptr, &generation).removed == releasing.removed + 1 && !generation,
                "dm104 a released drawable stayed registered");
    }
    const auto totals = broker(window);
    printf("dm104 drawable: window bind, GL_BACK/GL_FRONT pair, resize, fixed source, depths 4/0xb/0xd, switch, clear "
           "and release; broker opens=%u queries=%u registers=%u unregisters=%u removed=%u bad_ports=%u\n",
           totals.opens, totals.queries, totals.registers, totals.unregisters, totals.removed, totals.badPorts);
    require(totals.badPorts == 0 && totals.opens == 1, "dm104 the broker saw a bad port or more than one open");
}

// B. A frame into GL_FRONT and AppKit's front-buffer copy of it, both by Apple's renderer on the Direct device.
static void dm104PresentCopy(id<MTLDevice> device)
{
    using namespace dm104Fixture;
    const auto windowBind = symbol<decltype(&::piano_phase3_host_gl_bind)>("piano_phase3_host_gl_bind");
    auto handDevice = symbol<decltype(&::piano_phase3_host_gl_device)>("piano_phase3_host_gl_device");
    auto handed = symbol<decltype(&::piano_phase3_host_gl_device_handed)>("piano_phase3_host_gl_device_handed");
    handDevice((__bridge void*)device);
    setenv("GLR_OVERRIDE_MTL_INDEX", "0", 1);
    constexpr uint32_t window = 0x311;
    constexpr GLsizei width = 64, height = 48;
    windowBind(window, width, height, 0x4004);
    id drawable = [(id<DM104GLDevice>)device newGLDrawable];
    require(drawable && bind(drawable, window, 0x4000, 4) == 0, "dm104 present: the window bind failed");
    IOSurfaceRef front = lookup(drawable, 1);
    require(front != nullptr, "dm104 present: no GL_FRONT surface");
    // AppKit's pooled destination (NSIOSurfacePool: format, width, height, bytes per element).
    IOSurfaceRef pooled = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (__bridge NSString*)kIOSurfaceWidth: @(width), (__bridge NSString*)kIOSurfaceHeight: @(height),
        (__bridge NSString*)kIOSurfaceBytesPerElement: @4, (__bridge NSString*)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    require(pooled != nullptr, "dm104 present: no pooled surface");
    const auto before = readStats();

    @autoreleasepool {
        const CGLPixelFormatAttribute attributes[] = {kCGLPFAAccelerated, kCGLPFANoRecovery, kCGLPFAColorSize,
                                                      (CGLPixelFormatAttribute)24, kCGLPFAOpenGLProfile,
                                                      (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
                                                      (CGLPixelFormatAttribute)0};
        CGLPixelFormatObj format = nullptr;
        GLint count = 0;
        require(CGLChoosePixelFormat(attributes, &format, &count) == kCGLNoError && count > 0, "dm104 pixel format");
        CGLContextObj context = nullptr;
        require(CGLCreateContext(format, nullptr, &context) == kCGLNoError && context, "dm104 context");
        CGLDestroyPixelFormat(format);
        CGLSetCurrentContext(context);

        // Textures of the two IOSurfaces, as the renderer and AppKit make them (rectangle targets).
        GLuint textures[2] = {}, framebuffers[2] = {};
        glGenTextures(2, textures);
        glGenFramebuffersEXT(2, framebuffers);
        IOSurfaceRef surfaces[2] = {front, pooled};
        for (unsigned i = 0; i < 2; ++i) {
            glBindTexture(GL_TEXTURE_RECTANGLE_ARB, textures[i]);
            require(CGLTexImageIOSurface2D(context, GL_TEXTURE_RECTANGLE_ARB, GL_RGBA, width, height, GL_BGRA,
                                           GL_UNSIGNED_INT_8_8_8_8_REV, surfaces[i], 0) == kCGLNoError,
                    "dm104 present: CGLTexImageIOSurface2D refused a drawable surface");
            glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffers[i]);
            glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_RECTANGLE_ARB,
                                      textures[i], 0);
            require(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT,
                    "dm104 present: a drawable surface is not a complete framebuffer");
        }
        // The application's frame into GL_FRONT.
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffers[0]);
        glViewport(0, 0, width, height);
        glClearColor(0.25f, 0.5f, 0.75f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glFinish();
        require(glGetError() == GL_NO_ERROR, "dm104 present: the frame raised a GL error");

        // -[NSIOAccelSurface frontBuffer]: viewport and orthographic projection, the source as a rectangle
        // texture, a quad from client memory (vertex and texture coordinates share it), fixed function.
        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, framebuffers[1]);
        glViewport(0, 0, width, height);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(0, width, 0, height, -1, 1);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glEnable(GL_TEXTURE_RECTANGLE_ARB);
        glBindTexture(GL_TEXTURE_RECTANGLE_ARB, textures[0]);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        const GLfloat quad[8] = {0, 0, GLfloat(width), 0, GLfloat(width), GLfloat(height), 0, GLfloat(height)};
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glVertexPointer(2, GL_FLOAT, 0, quad);
        glTexCoordPointer(2, GL_FLOAT, 0, quad);
        glDrawArrays(GL_QUADS, 0, 4);
        glFlushRenderAPPLE();
        glFinish();
        require(glGetError() == GL_NO_ERROR, "dm104 present: the front-buffer copy raised a GL error");
        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisable(GL_TEXTURE_RECTANGLE_ARB);

        glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, 0);
        glDeleteFramebuffersEXT(2, framebuffers);
        glDeleteTextures(2, textures);
        CGLSetCurrentContext(nullptr);
        CGLDestroyContext(context);
    }
    CFRelease(pooled);
    CFRelease(front);
    ((int (*)(id, SEL))objc_msgSend)(drawable, sel_registerName("clearDrawable"));
    drawable = nil;
    const auto after = readStats();
    printf("dm104 present copy: Apple's renderer drew into GL_FRONT and copied it like AppKit's front buffer; device "
           "handed %u time(s), %u render submission(s), %u draw(s), %u imported write(s)\n", handed(),
           after.renders - before.renders, after.draws - before.draws, after.importedWrites - before.importedWrites);
    require(handed() > 0, "dm104 present: the GL renderer did not take the Direct device");
    require(after.renders > before.renders && after.draws > before.draws,
            "dm104 present: the copy did not reach the Direct device as a render pass with a draw");
}

static void dm104(id<MTLDevice> device, char** argv)
{
    (void)argv;
    dm104Contract(device);
    dm104PresentCopy(device);
}
