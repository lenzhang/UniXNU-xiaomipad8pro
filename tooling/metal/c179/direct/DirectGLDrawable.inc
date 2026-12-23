/* SPDX-License-Identifier: MIT */
// Windowed OpenGL on the Direct device: the GL drawable AppleMetalOpenGLRenderer asks for.
//
// Path (27.3, traced from the renderer, AppKit and SkyLight; host case dm-104 follows it):
//   NSOpenGLContext setView: -> CGLSetSurface(ctx, conn, window, SkyLight surface ID)
//   -> GLE gliAttachDrawable -> renderer gldAttachDrawable -> [device newGLDrawable]
//   -> GLRDrawable::attachDrawable: setSwapRectX:y:w:h:, setSwapInterval:limit:,
//      setDrawableSurface:mode:colorDepthMode:face:level:volatile:fixedSource:scaleOptions:scaledWidth:scaledHeight:
//      (0 = bound; nonzero: once more after updateDrawableDepth, which asks the device
//      getSurfaceMode:width:height:forId: for the window's colour depth), then width, height,
//      surfaceWidth, surfaceHeight;
//   -> on each attachment: lookupIOSurfaceAtIndex: (0 = GL_BACK, 1 = GL_FRONT; the renderer
//      CFReleases every non-NULL answer) -> newTextureWithDescriptor:iosurface:plane:;
//   -> flush: the renderer blits the GL framebuffer into that IOSurface; AppKit's
//      -[NSIOAccelSurface frontBuffer] copies the front one (found by surface ID in the renderer's
//      own drawable map) into its CAImageQueue. Nothing on this path needs a kernel copy.
//
// The window's size and mode live in the kernel: SkyLight binds the window surface in this task
// through the IOAccel surface client (types 0/0x20, PianoGLSurfaceClient, selectors 7 and 9).
// A second connection of type 0 on the same accelerator reads them back (Query, selector 20) and
// registers this drawable's two IOSurfaces for that surface (Register 21 / Unregister 22), which
// SkyLight's indexed route exports again (Control 16, op 0x14). The ABI is the kernel's own
// (package/PianoA830/adreno830/NativeAdrenoSurfaceClient.h, README "Windowed OpenGL on Piano").

#include <IOKit/IOKitLib.h>
#include <cstdarg>

namespace {

constexpr uint32_t kDirectGLBrokerQuery = 20;
constexpr uint32_t kDirectGLBrokerRegister = 21;
constexpr uint32_t kDirectGLBrokerUnregister = 22;
constexpr uint32_t kDirectGLMaxDimension = 16384;

struct DirectGLBroker {
    os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    io_connect_t connection = IO_OBJECT_NULL;
    bool tried = false;
};

DirectGLBroker& directGLBroker()
{
    [[clang::no_destroy]] static DirectGLBroker broker;
    return broker;
}

void directGLLog(const char* format, ...) __attribute__((format(printf, 1, 2)));
void directGLLog(const char* format, ...)
{
    char text[320];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof text, format, arguments);
    va_end(arguments);
    [[clang::no_destroy]] static os_log_t const log = os_log_create("com.unixnu.piano.direct", "gl");
    os_log(log, "%{public}s", text);
    fprintf(stderr, "native-metal direct: %s\n", text);
}

// One connection per process, opened on first use. A kernel without the GL surface client
// (piano-gpu-gl-surface-client=0) refuses the open; that answer is kept for the process.
io_connect_t directGLBrokerConnection()
{
    auto& broker = directGLBroker();
    os_unfair_lock_lock(&broker.lock);
    if (!broker.tried && gDirectDeviceState && gDirectDeviceState->port) {
        broker.tried = true;
        io_connect_t connection = IO_OBJECT_NULL;
        const kern_return_t status = IOServiceOpen(gDirectDeviceState->port, mach_task_self(), 0, &connection);
        if (status == KERN_SUCCESS && connection)
            broker.connection = connection;
        os_unfair_lock_unlock(&broker.lock);
        directGLLog("GL broker open type=0 status=0x%08x", (unsigned)status);
        os_unfair_lock_lock(&broker.lock);
    }
    const io_connect_t connection = broker.connection;
    os_unfair_lock_unlock(&broker.lock);
    return connection;
}

struct DirectGLSurfaceInfo {
    bool found = false;
    uint32_t width = 0, height = 0;
    uint64_t mode = 0;
};

// Query (20): [found, width, height, mode] for this task's surface ID.
IOReturn directGLQuery(io_connect_t connection, uint32_t sid, DirectGLSurfaceInfo& info)
{
    info = {};
    if (!connection)
        return kIOReturnNotOpen;
    const uint64_t input = sid;
    uint64_t output[4] = {};
    uint32_t count = 4;
    const kern_return_t status = IOConnectCallScalarMethod(connection, kDirectGLBrokerQuery, &input, 1, output, &count);
    if (status != KERN_SUCCESS)
        return status;
    if (count < 4)
        return kIOReturnError;
    info.found = output[0] != 0;
    if (info.found && output[1] && output[2] && output[1] <= kDirectGLMaxDimension &&
        output[2] <= kDirectGLMaxDimension) {
        info.width = uint32_t(output[1]);
        info.height = uint32_t(output[2]);
    }
    info.mode = output[3];
    return kIOReturnSuccess;
}

// The renderer's colour depths (GLRDrawable::attachDrawable accepts 4, 0xb, 0xc, 0xd, 0xf).
void directGLFormat(uint32_t depth, uint32_t& format, uint32_t& bytes)
{
    switch (depth & 0xf) {
    case 0xb: case 0xc: format = 'RGhA'; bytes = 8; break;
    case 0xd: format = 'RGfA'; bytes = 16; break;
    case 0xf: format = 'R10k'; bytes = 4; break;
    default: format = 'BGRA'; bytes = 4; break;
    }
}

IOSurfaceRef directGLCreateSurface(uint32_t width, uint32_t height, uint32_t format, uint32_t bytes)
{
    const size_t row = (size_t(width) * bytes + 255) & ~size_t(255);
    // Four-row padding: the tiler's GMEM bins are 16x4 pixels.
    const size_t rows = (size_t(height) + 3) & ~size_t(3);
    NSDictionary* base = @{
        (__bridge NSString*)kIOSurfaceWidth: @(width),
        (__bridge NSString*)kIOSurfaceHeight: @(height),
        (__bridge NSString*)kIOSurfaceBytesPerElement: @(bytes),
        (__bridge NSString*)kIOSurfaceBytesPerRow: @(row),
        (__bridge NSString*)kIOSurfaceAllocSize: @(row * rows),
        (__bridge NSString*)kIOSurfacePixelFormat: @(format),
    };
    // Write-combined like the window server's own surfaces; the GPU writes them, the CPU never reads them.
    NSMutableDictionary* combined = [base mutableCopy];
    combined[(__bridge NSString*)kIOSurfaceCacheMode] = @(kIOSurfaceMapWriteCombineCache);
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)combined);
    return surface ? surface : IOSurfaceCreate((__bridge CFDictionaryRef)base);
}

// A send right that does not count as a use (option 0x2): IOSurfaceIsInUse stays false while the
// kernel holds it, so the renderer's own reuse test of the surface is not blocked by the broker.
mach_port_t directGLSurfacePort(IOSurfaceRef surface)
{
    using CreateWithOptions = mach_port_t (*)(IOSurfaceRef, uint64_t);
    static const auto create = reinterpret_cast<CreateWithOptions>(dlsym(RTLD_DEFAULT, "IOSurfaceCreateMachPortWithOptions"));
    return create ? create(surface, 2) : IOSurfaceCreateMachPort(surface);
}

} // namespace

__attribute__((visibility("hidden")))
@interface NAMDirectGLDrawable : NSObject
- (int)setDrawableSurface:(uint32_t)sid mode:(uint64_t)mode colorDepthMode:(uint32_t)depth face:(uint32_t)face
                    level:(uint32_t)level volatile:(uint32_t)isVolatile fixedSource:(uint32_t)fixedSource
             scaleOptions:(uint32_t)scaleOptions scaledWidth:(uint32_t)scaledWidth scaledHeight:(uint32_t)scaledHeight;
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(uint64_t)index CF_RETURNS_RETAINED;
- (int)clearDrawable;
@end

@implementation NAMDirectGLDrawable {
    os_unfair_lock _lock;
    uint32_t _sid, _width, _height, _surfaceWidth, _surfaceHeight, _depth;
    uint64_t _mode, _generation;
    IOSurfaceRef _surfaces[2];
    int32_t _swapInterval, _swapLimit;
    uint32_t _swapRect[4];
}

- (instancetype)init
{
    if ((self = [super init])) {
        _lock = OS_UNFAIR_LOCK_INIT;
        _swapInterval = 1;
    }
    return self;
}

// Called with _lock held. Unregisters only the pair this drawable registered (the kernel ignores
// a stale generation, so a newer drawable of the same surface keeps its registration).
- (void)dropLocked
{
    if (_sid && _generation) {
        if (const io_connect_t connection = directGLBrokerConnection()) {
            const uint64_t input[2] = {_sid, _generation};
            IOConnectCallScalarMethod(connection, kDirectGLBrokerUnregister, input, 2, nullptr, nullptr);
        }
    }
    for (IOSurfaceRef& surface : _surfaces) {
        if (surface)
            CFRelease(surface);
        surface = nullptr;
    }
    _sid = _width = _height = _surfaceWidth = _surfaceHeight = _depth = 0;
    _mode = _generation = 0;
}

- (void)dealloc
{
    os_unfair_lock_lock(&_lock);
    [self dropLocked];
    os_unfair_lock_unlock(&_lock);
}

- (int)setDrawableSurface:(uint32_t)sid mode:(uint64_t)mode colorDepthMode:(uint32_t)depth face:(uint32_t)face
                    level:(uint32_t)level volatile:(uint32_t)isVolatile fixedSource:(uint32_t)fixedSource
             scaleOptions:(uint32_t)scaleOptions scaledWidth:(uint32_t)scaledWidth scaledHeight:(uint32_t)scaledHeight
{
    (void)face;
    (void)level;
    (void)isVolatile;
    (void)scaleOptions;
    os_unfair_lock_lock(&_lock);
    if (!sid) {
        [self dropLocked];
        os_unfair_lock_unlock(&_lock);
        return kIOReturnSuccess;
    }
    const io_connect_t connection = directGLBrokerConnection();
    DirectGLSurfaceInfo window;
    const IOReturn queried = directGLQuery(connection, sid, window);
    // The window's own size, unless the renderer fixed the source size (then the window scales it).
    const bool fixed = fixedSource && scaledWidth && scaledHeight;
    uint32_t width = fixed ? scaledWidth : (window.width ? window.width : scaledWidth);
    uint32_t height = fixed ? scaledHeight : (window.height ? window.height : scaledHeight);
    if (!width || !height || width > kDirectGLMaxDimension || height > kDirectGLMaxDimension) {
        os_unfair_lock_unlock(&_lock);
        directGLLog("GL drawable sid=%u mode=%#llx depth=%#x: no window size (query=0x%08x found=%d size=%ux%u "
                    "scaled=%ux%u fixed=%u)", sid, (unsigned long long)mode, depth, (unsigned)queried, int(window.found),
                    window.width, window.height, scaledWidth, scaledHeight, fixedSource);
        return kIOReturnNotReady;
    }
    const uint32_t surfaceWidth = window.width ? window.width : width;
    const uint32_t surfaceHeight = window.height ? window.height : height;
    const uint64_t windowMode = mode ? mode : window.mode;
    uint32_t format = 0, bytes = 0;
    directGLFormat(depth, format, bytes);

    if (_sid == sid && _width == width && _height == height && _surfaces[0] && _surfaces[1] &&
        IOSurfaceGetPixelFormat(_surfaces[0]) == format && (_generation || !connection)) {
        _surfaceWidth = surfaceWidth;
        _surfaceHeight = surfaceHeight;
        _mode = windowMode;
        _depth = depth;
        os_unfair_lock_unlock(&_lock);
        return kIOReturnSuccess;
    }

    IOSurfaceRef next[2] = {directGLCreateSurface(width, height, format, bytes),
                            directGLCreateSurface(width, height, format, bytes)};
    if (!next[0] || !next[1]) {
        for (IOSurfaceRef surface : next)
            if (surface)
                CFRelease(surface);
        os_unfair_lock_unlock(&_lock);
        directGLLog("GL drawable sid=%u: no IOSurface for %ux%u format %#x", sid, width, height, format);
        return kIOReturnNoMemory;
    }
    // Register the pair for SkyLight's indexed route. The in-process present (AppKit's front-buffer copy)
    // does not depend on it, so a refusal is reported and the drawable is still bound.
    uint64_t generation = 0;
    IOReturn registered = kIOReturnNotOpen;
    if (connection && window.found) {
        const mach_port_t ports[2] = {directGLSurfacePort(next[0]), directGLSurfacePort(next[1])};
        if (MACH_PORT_VALID(ports[0]) && MACH_PORT_VALID(ports[1])) {
            const uint64_t input[4] = {sid, ports[0], ports[1], windowMode};
            uint32_t count = 1;
            registered = IOConnectCallScalarMethod(connection, kDirectGLBrokerRegister, input, 4, &generation, &count);
            if (registered == KERN_SUCCESS && (count != 1 || !generation))
                registered = kIOReturnError;
        } else {
            registered = kIOReturnNoResources;
        }
        // The kernel keeps its own reference to each send right.
        for (mach_port_t port : ports)
            if (MACH_PORT_VALID(port))
                mach_port_deallocate(mach_task_self(), port);
        if (registered != KERN_SUCCESS)
            generation = 0;
    }
    // A pair registered for another surface goes now; the same surface was replaced by the kernel.
    if (_sid && _sid != sid && _generation && connection) {
        const uint64_t input[2] = {_sid, _generation};
        IOConnectCallScalarMethod(connection, kDirectGLBrokerUnregister, input, 2, nullptr, nullptr);
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (_surfaces[i])
            CFRelease(_surfaces[i]);
        _surfaces[i] = next[i];
    }
    _sid = sid;
    _width = width;
    _height = height;
    _surfaceWidth = surfaceWidth;
    _surfaceHeight = surfaceHeight;
    _mode = windowMode;
    _depth = depth;
    _generation = generation;
    const uint32_t ids[2] = {IOSurfaceGetID(next[0]), IOSurfaceGetID(next[1])};
    os_unfair_lock_unlock(&_lock);
    char registration[40];
    if (connection && window.found)
        snprintf(registration, sizeof registration, "0x%08x", (unsigned)registered);
    else
        snprintf(registration, sizeof registration, "none");
    directGLLog("GL drawable bound sid=%u mode=%#llx depth=%#x size=%ux%u window=%ux%u found=%d query=0x%08x "
                "register=%s generation=%llu buffers=%u,%u", sid, (unsigned long long)windowMode, depth, width, height,
                surfaceWidth, surfaceHeight, int(window.found), (unsigned)queried, registration,
                (unsigned long long)generation, ids[0], ids[1]);
    return kIOReturnSuccess;
}

- (IOSurfaceRef)lookupIOSurfaceAtIndex:(uint64_t)index
{
    os_unfair_lock_lock(&_lock);
    IOSurfaceRef surface = index < 2 ? _surfaces[index] : nullptr;
    if (surface)
        CFRetain(surface);
    os_unfair_lock_unlock(&_lock);
    return surface;
}

- (int)clearDrawable
{
    os_unfair_lock_lock(&_lock);
    [self dropLocked];
    os_unfair_lock_unlock(&_lock);
    return kIOReturnSuccess;
}

- (uint32_t)width
{
    os_unfair_lock_lock(&_lock);
    const uint32_t value = _width;
    os_unfair_lock_unlock(&_lock);
    return value;
}

- (uint32_t)height
{
    os_unfair_lock_lock(&_lock);
    const uint32_t value = _height;
    os_unfair_lock_unlock(&_lock);
    return value;
}

- (uint32_t)surfaceWidth
{
    os_unfair_lock_lock(&_lock);
    const uint32_t value = _surfaceWidth;
    os_unfair_lock_unlock(&_lock);
    return value;
}

- (uint32_t)surfaceHeight
{
    os_unfair_lock_lock(&_lock);
    const uint32_t value = _surfaceHeight;
    os_unfair_lock_unlock(&_lock);
    return value;
}

- (uint64_t)windowMode
{
    os_unfair_lock_lock(&_lock);
    const uint64_t value = _mode;
    os_unfair_lock_unlock(&_lock);
    return value;
}

// The renderer keeps its own swap rectangle and pacing; these record what it set.
- (int)setSwapRectX:(uint32_t)x y:(uint32_t)y w:(uint32_t)w h:(uint32_t)h
{
    os_unfair_lock_lock(&_lock);
    _swapRect[0] = x;
    _swapRect[1] = y;
    _swapRect[2] = w;
    _swapRect[3] = h;
    os_unfair_lock_unlock(&_lock);
    return kIOReturnSuccess;
}

- (int)setSwapInterval:(int32_t)interval limit:(int32_t)limit
{
    os_unfair_lock_lock(&_lock);
    _swapInterval = interval;
    _swapLimit = limit;
    os_unfair_lock_unlock(&_lock);
    return kIOReturnSuccess;
}

- (int)signalSharedEvent:(id)event value:(uint64_t)value operation:(uint64_t)operation
{
    (void)operation;
    if ([event respondsToSelector:@selector(setSignaledValue:)]) {
        directrecord::InternalSignal internal;
        [(id<MTLSharedEvent>)event setSignaledValue:value];
    }
    return kIOReturnSuccess;
}
@end
