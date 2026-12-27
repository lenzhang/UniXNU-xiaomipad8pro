/* SPDX-License-Identifier: MIT */
// dm-220: shared texture handles. A texture of newSharedTextureWithDescriptor: is an IOSurface that
// Metal's base class makes from the device's own geometry; its handle names that surface, and the
// surface is all another process gets. The case checks the geometry the device gives, that a handle
// opens the same memory in this process, and the same between two processes: a child makes the texture,
// draws nothing, writes known words, sends the surface's port and exits before the parent opens it.
// The two processes are two runs of this host; the port goes through the task's registered ports.
// No shader runs here: colours written by a shader in one process and read in another are tablet rows.

#include <crt_externs.h>
#include <mach/mach.h>
#include <spawn.h>
#include <sys/wait.h>

namespace dm220Fixture {

constexpr unsigned width = 61, height = 37;
constexpr const char* peerVariable = "NAM_DM220_PEER";

// Metal's own words for what a shared texture is made of; they are in no public header.
IOSurfaceRef surfaceOf(MTLSharedTextureHandle* handle)
{
    return handle ? ((IOSurfaceRef (*)(id, SEL))objc_msgSend)(handle, sel_registerName("ioSurface")) : nullptr;
}
MTLSharedTextureHandle* handleOf(IOSurfaceRef surface, NSString* label)
{
    return ((id (*)(id, SEL, IOSurfaceRef, NSString*))objc_msgSend)([MTLSharedTextureHandle alloc],
        sel_registerName("initWithIOSurface:label:"), surface, label);
}
NSMutableDictionary* properties(id<MTLDevice> device, MTLTextureDescriptor* descriptor)
{
    // The copy is the caller's.
    auto call = (void* (*)(id, SEL, id))objc_msgSend;
    return (__bridge_transfer NSMutableDictionary*)call(device, sel_registerName("copyIOSurfaceSharedTextureProperties:"), descriptor);
}

// Metal writes the device's registry ID into the surface and a handle finds its device by it, among the
// system's. The mock's ID names none, so for this case the device answers with that of this Mac's own
// device (only its ID is used: no work goes to it). On the tablet the system's device is this driver's.
bool answerSystemRegistryID(id<MTLDevice> device)
{
    static uint64_t system = 0;
    system = MTLCreateSystemDefaultDevice().registryID;
    if (!system)
        return false;
    Method method = class_getInstanceMethod(object_getClass(device), @selector(registryID));
    class_replaceMethod(object_getClass(device), @selector(registryID),
                        imp_implementationWithBlock(^uint64_t(id) { return system; }), method_getTypeEncoding(method));
    return device.registryID == system;
}

struct PortMessage {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t surface;
    mach_msg_trailer_t trailer; // receive only
};

MTLTextureDescriptor* described(MTLPixelFormat format, NSUInteger w, NSUInteger h)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    return desc;
}

uint32_t word(unsigned x, unsigned y) { return 0x5a000000u | y << 12 | x; }

void write(IOSurfaceRef surface)
{
    require(IOSurfaceLock(surface, 0, nullptr) == kIOReturnSuccess, "dm220 lock the surface to write");
    auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
    const size_t pitch = IOSurfaceGetBytesPerRow(surface);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            const uint32_t value = word(x, y);
            std::memcpy(base + y * pitch + x * 4, &value, 4);
        }
    IOSurfaceUnlock(surface, 0, nullptr);
}

bool written(IOSurfaceRef surface)
{
    require(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm220 lock the surface to read");
    const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface));
    const size_t pitch = IOSurfaceGetBytesPerRow(surface);
    bool same = true;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            uint32_t value = 0;
            std::memcpy(&value, base + y * pitch + x * 4, 4);
            same &= value == word(x, y);
        }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    return same;
}

// Another run of this host with the same case. It inherits the registered port `reply`.
pid_t startPeer(char** argv, mach_port_t reply)
{
    require(mach_ports_register(mach_task_self(), &reply, 1) == KERN_SUCCESS, "dm220 register the reply port");
    require(setenv(peerVariable, "1", 1) == 0, "dm220 name the peer");
    pid_t pid = 0;
    const int status = posix_spawn(&pid, argv[0], nullptr, nullptr, argv, *_NSGetEnviron());
    unsetenv(peerVariable);
    mach_port_t none = MACH_PORT_NULL;
    mach_ports_register(mach_task_self(), &none, 0);
    require(status == 0, "dm220 start the peer");
    return pid;
}

void exporter(id<MTLDevice> device)
{
    mach_port_array_t ports = nullptr;
    mach_msg_type_number_t count = 0;
    require(mach_ports_lookup(mach_task_self(), &ports, &count) == KERN_SUCCESS && count >= 1 && ports[0],
            "dm220 the peer's reply port");
    id<MTLTexture> texture = [device newSharedTextureWithDescriptor:described(MTLPixelFormatBGRA8Unorm, width, height)];
    MTLSharedTextureHandle* handle = [texture newSharedTextureHandle];
    require(surfaceOf(handle), "dm220 the peer's handle");
    write(surfaceOf(handle));
    PortMessage message{};
    message.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
    message.header.msgh_size = offsetof(PortMessage, trailer);
    message.header.msgh_remote_port = ports[0];
    message.body.msgh_descriptor_count = 1;
    message.surface.name = IOSurfaceCreateMachPort(surfaceOf(handle));
    message.surface.disposition = MACH_MSG_TYPE_MOVE_SEND;
    message.surface.type = MACH_MSG_PORT_DESCRIPTOR;
    require(mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, message.header.msgh_size, 0, MACH_PORT_NULL,
                     5000, MACH_PORT_NULL) == KERN_SUCCESS, "dm220 send the surface");
}

} // namespace dm220Fixture

static void dm220(id<MTLDevice> device, char** argv)
{
    using namespace dm220Fixture;
    const bool findable = answerSystemRegistryID(device);
    if (getenv(peerVariable)) {
        require(findable, "dm220 the peer's registry ID");
        exporter(device);
        return;
    }
    require(((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName("supportsSharedTextureHandles")), "dm220 the device answers that it shares textures");

    // What the device tells Metal of the surface: Metal adds to this dictionary, so it must be mutable.
    struct Row { MTLPixelFormat format; unsigned bytes; };
    for (const Row row : {Row{MTLPixelFormatR8Unorm, 1}, {MTLPixelFormatRG8Unorm, 2}, {MTLPixelFormatBGRA8Unorm, 4},
                          {MTLPixelFormatBGRA8Unorm_sRGB, 4}, {MTLPixelFormatRGB10A2Unorm, 4},
                          {MTLPixelFormatRGBA16Float, 8}, {MTLPixelFormatRGBA32Float, 16}}) {
        for (const unsigned w : {1u, 61u, 64u, 1025u}) {
            auto* desc = described(row.format, w, height);
            auto* surface = properties(device, desc);
            require([surface isKindOfClass:NSMutableDictionary.class], "dm220 mutable surface properties");
            surface[@"NAMDirectHostProbe"] = @1;
            const auto number = [&](CFStringRef key) { return [surface[(__bridge NSString*)key] unsignedIntegerValue]; };
            const NSUInteger pitch = number(kIOSurfaceBytesPerRow);
            require(number(kIOSurfaceWidth) == w && number(kIOSurfaceHeight) == height &&
                    number(kIOSurfaceBytesPerElement) == row.bytes && pitch >= w * row.bytes &&
                    pitch % [device minimumLinearTextureAlignmentForPixelFormat:row.format] == 0 &&
                    number(kIOSurfaceAllocSize) >= pitch * height, "dm220 the surface's geometry");
        }
    }
    // One 2D image of whole texels is all a surface can carry.
    auto* levels = described(MTLPixelFormatBGRA8Unorm, 64, 64);
    levels.mipmapLevelCount = 3;
    auto* layers = described(MTLPixelFormatBGRA8Unorm, 64, 64);
    layers.textureType = MTLTextureType2DArray;
    layers.arrayLength = 2;
    auto* samples = described(MTLPixelFormatBGRA8Unorm, 64, 64);
    samples.textureType = MTLTextureType2DMultisample;
    samples.sampleCount = 4;
    auto* memoryless = described(MTLPixelFormatBGRA8Unorm, 64, 64);
    memoryless.storageMode = MTLStorageModeMemoryless;
    for (MTLTextureDescriptor* refused in @[levels, layers, samples, memoryless, described(MTLPixelFormatBC1_RGBA, 64, 64),
             described(MTLPixelFormatInvalid, 64, 64), described(MTLPixelFormatDepth32Float_Stencil8, 64, 64)])
        require(!properties(device, refused), "dm220 a texture no surface can carry");
    require(!properties(device, nil), "dm220 no descriptor");

    if (!findable) {
        puts("SKIP: shared texture handles: this Mac has no Metal device for a handle to name (geometry checked)");
        return;
    }
    for (SEL inherited : {@selector(newSharedTextureWithDescriptor:), @selector(newSharedTextureWithHandle:)})
        require(class_getMethodImplementation(object_getClass(device), inherited) ==
                class_getMethodImplementation(objc_getClass("_MTLDevice"), inherited), "dm220 Metal's own shared texture methods");
    // The same process: both textures are the same memory.
    id<MTLTexture> reopened;
    __weak id<MTLTexture> gone;
    @autoreleasepool {
        id<MTLTexture> image = [device newSharedTextureWithDescriptor:described(MTLPixelFormatBGRA8Unorm, width, height)];
        require(image.isShareable && image.iosurface && image.width == width && image.height == height &&
                image.pixelFormat == MTLPixelFormatBGRA8Unorm, "dm220 a shared texture");
        image.label = @"dm220 shared";
        MTLSharedTextureHandle* handle = [image newSharedTextureHandle];
        require(handle && [handle.label isEqualToString:@"dm220 shared"] &&
                surfaceOf(handle) == image.iosurface, "dm220 the texture's handle");
        reopened = [device newSharedTextureWithHandle:handle];
        require(reopened && reopened != image && reopened.isShareable && reopened.width == width && reopened.height == height &&
                reopened.pixelFormat == MTLPixelFormatBGRA8Unorm &&
                [(id)reopened gpuAddress] == [(id)image gpuAddress], "dm220 the handle opens the same memory");

        // The surface outlives the texture that made it for as long as the handle or a texture of it does.
        gone = image;
        write(image.iosurface);
    }
    require(!gone && written(reopened.iosurface), "dm220 the reopened texture keeps the memory");

    // Not a shared texture: no handle, and nothing is counted as opened.
    auto* plain = described(MTLPixelFormatBGRA8Unorm, 64, 64);
    require(![[device newTextureWithDescriptor:plain] newSharedTextureHandle], "dm220 a private texture has no handle");
    // A surface's second plane, or a view of a texture, is not what its handle would open.
    id<MTLTexture> view = [reopened newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
    require(view && !view.shareable && ![view newSharedTextureHandle], "dm220 a view of another format has no handle");
    view = [reopened newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    require(view.shareable && surfaceOf([view newSharedTextureHandle]) == reopened.iosurface,
            "dm220 a view of the same image has its handle");
    NSDictionary* video = @{(__bridge NSString*)kIOSurfaceWidth: @64, (__bridge NSString*)kIOSurfaceHeight: @64,
        (__bridge NSString*)kIOSurfacePixelFormat: @('420v'), (__bridge NSString*)kIOSurfacePlaneInfo: @[
            @{(__bridge NSString*)kIOSurfacePlaneWidth: @64, (__bridge NSString*)kIOSurfacePlaneHeight: @64,
              (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @1, (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @64,
              (__bridge NSString*)kIOSurfacePlaneOffset: @0, (__bridge NSString*)kIOSurfacePlaneSize: @4096},
            @{(__bridge NSString*)kIOSurfacePlaneWidth: @32, (__bridge NSString*)kIOSurfacePlaneHeight: @32,
              (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @2, (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @64,
              (__bridge NSString*)kIOSurfacePlaneOffset: @4096, (__bridge NSString*)kIOSurfacePlaneSize: @2048}],
        (__bridge NSString*)kIOSurfaceAllocSize: @16384, @"kMetalRegistryID": @(device.registryID)};
    IOSurfaceRef planes = IOSurfaceCreate((__bridge CFDictionaryRef)video);
    require(planes, "dm220 a video surface");
    auto* chromaDesc = described(MTLPixelFormatRG8Unorm, 32, 32);
    chromaDesc.storageMode = MTLStorageModeShared;
    id<MTLTexture> chroma = [device newTextureWithDescriptor:chromaDesc iosurface:planes plane:1];
    auto* lumaDesc = described(MTLPixelFormatR8Unorm, 64, 64);
    lumaDesc.storageMode = MTLStorageModeShared;
    id<MTLTexture> luma = [device newTextureWithDescriptor:lumaDesc iosurface:planes plane:0];
    // Metal recorded no texture in this surface, so a handle of either plane would open nothing.
    for (id<MTLTexture> plane : {luma, chroma})
        require(plane && !plane.shareable && ![plane newSharedTextureHandle], "dm220 a video plane has no handle");
    CFRelease(planes);

    // A hundred open and close rounds leave no import behind.
    const auto imports = [&] {
        return ((NSUInteger (*)(id, SEL))objc_msgSend)(device, sel_registerName("directIOSurfaceImportCacheCount"));
    };
    const NSUInteger before = imports();
    for (unsigned i = 0; i < 100; ++i) {
        @autoreleasepool {
            id<MTLTexture> one = [device newSharedTextureWithDescriptor:described(MTLPixelFormatBGRA8Unorm, 64, 64)];
            id<MTLTexture> two = [device newSharedTextureWithHandle:[one newSharedTextureHandle]];
            require(two && [(id)two gpuAddress] == [(id)one gpuAddress], "dm220 a round");
        }
    }
    require(imports() == before, "dm220 rounds of shared textures keep memory");

    // Two processes. The exporter has exited before its surface is opened here.
    mach_port_t receive = MACH_PORT_NULL;
    require(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &receive) == KERN_SUCCESS &&
            mach_port_insert_right(mach_task_self(), receive, receive, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS,
            "dm220 the reply port");
    const pid_t peer = startPeer(argv, receive);
    int status = 0;
    require(waitpid(peer, &status, 0) == peer && WIFEXITED(status) && WEXITSTATUS(status) == 0, "dm220 the peer's exit");
    PortMessage message{};
    require(mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), receive, 5000,
                     MACH_PORT_NULL) == KERN_SUCCESS, "dm220 receive the surface");
    IOSurfaceRef theirs = IOSurfaceLookupFromMachPort(message.surface.name);
    mach_port_deallocate(mach_task_self(), message.surface.name);
    mach_port_mod_refs(mach_task_self(), receive, MACH_PORT_RIGHT_RECEIVE, -1);
    require(theirs, "dm220 the peer's surface after its exit");
    MTLSharedTextureHandle* opened = handleOf(theirs, @"dm220 peer");
    CFRelease(theirs);
    id<MTLTexture> foreign = [device newSharedTextureWithHandle:opened];
    opened = nil;
    require(foreign && foreign.width == width && foreign.height == height && foreign.pixelFormat == MTLPixelFormatBGRA8Unorm &&
            written(foreign.iosurface), "dm220 the peer's texture");
    // It takes part in this process's work like any other texture.
    id<MTLBuffer> out = [device newBufferWithLength:256 * height options:MTLResourceStorageModeShared];
    auto commands = [[device newCommandQueue] commandBuffer];
    auto blit = [commands blitCommandEncoder];
    [blit copyFromTexture:foreign sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toBuffer:out destinationOffset:0
      destinationBytesPerRow:256 destinationBytesPerImage:256 * height];
    [blit endEncoding];
    finish(commands);
    puts("shared texture handles: geometry, one process, 100 rounds, a peer that exited");
}
