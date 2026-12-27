/* SPDX-License-Identifier: MIT */
// Shared textures between two processes, on whatever Metal device it is given: the system's, or with
// --bundle this driver over the host's mock kernel. Both processes are runs of this program. A handle
// crosses as its own coder writes it (a surface and a label). Every byte compared was copied by a
// command buffer, or, for the planes of an ordinary surface, written by the CPU. Built with
// SHARE_FIXTURE (run.py) it is the frontend without an engine, and the CPU copies through the surface.
// The stream follows the donor's surface.between-processes case (tooling/conformance/direct-metal).
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <IOSurface/IOSurfaceObjC.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <crt_externs.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "DirectBundleHost.hpp"

namespace {

id<MTLDevice> device;
id<MTLCommandQueue> queue;
bool direct;   // this driver, not the reference
#ifdef SHARE_FIXTURE
constexpr bool engine = false;
} // namespace
id<MTLDevice> openFixture(uint64_t registryID);
namespace {
#else
constexpr bool engine = true;
#endif
unsigned checks, failures, reference;
char** arguments;
constexpr const char* roleVariable = "NAM_SHARE_ROLE";

void stop(const char* what)
{
    std::fprintf(stderr, "STOP %s\n", what);
    std::fflush(stdout);
    _exit(2);
}
void need(bool ok, const char* what) { if (!ok) stop(what); }
void check(bool ok, const std::string& what)
{
    ++checks;
    if (!ok) {
        ++failures;
        printf("FAIL %s\n", what.c_str());
    }
}

// ---- a handle's own coding, with the values kept instead of sent

} // namespace

@interface NSObject (NativeAdrenoMetalDevice)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

@interface HandleCoder : NSCoder
@property(nonatomic, readonly) NSMutableDictionary<NSString*, id>* values;
@end
@implementation HandleCoder
- (instancetype)init
{
    if ((self = [super init]))
        _values = [NSMutableDictionary new];
    return self;
}
- (BOOL)allowsKeyedCoding { return YES; }
- (BOOL)requiresSecureCoding { return YES; }
- (BOOL)containsValueForKey:(NSString*)key { return _values[key] != nil; }
- (void)encodeObject:(id)object forKey:(NSString*)key { _values[key] = object; }
- (id)decodeObjectOfClass:(Class)type forKey:(NSString*)key
{
    return [_values[key] isKindOfClass:type] ? _values[key] : nil;
}
- (id)decodeObjectOfClasses:(NSSet<Class>*)types forKey:(NSString*)key { return _values[key]; }
- (id)decodeObjectForKey:(NSString*)key { return _values[key]; }
@end

namespace {

// ---- messages

struct Body {
    uint32_t op, format, width, height, usage, seed, plane;
    uint32_t hasLabel;
    char surfaceKey[32], labelKey[32], label[64];
};
struct Message {
    mach_msg_header_t header;
    mach_msg_body_t descriptors;
    mach_msg_port_descriptor_t port;
    Body body;
    mach_msg_trailer_t trailer;
};

struct Channel {
    mach_port_t in = MACH_PORT_NULL, out = MACH_PORT_NULL;
    void send(const Body& body, mach_port_t port = MACH_PORT_NULL, mach_msg_type_name_t right = MACH_MSG_TYPE_MOVE_SEND) const
    {
        Message m{};
        m.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
        m.header.msgh_size = offsetof(Message, trailer);
        m.header.msgh_remote_port = out;
        m.descriptors.msgh_descriptor_count = 1;
        m.port.name = port;
        m.port.disposition = port ? right : mach_msg_type_name_t(MACH_MSG_TYPE_COPY_SEND);
        m.port.type = MACH_MSG_PORT_DESCRIPTOR;
        m.body = body;
        need(mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, m.header.msgh_size, 0, MACH_PORT_NULL, 20000,
                      MACH_PORT_NULL) == KERN_SUCCESS, "send to the other process");
    }
    void send(uint32_t op) const { send(Body{.op = op}); }
    Body receive(mach_port_t* port = nullptr) const
    {
        Message m{};
        need(mach_msg(&m.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), in, 20000, MACH_PORT_NULL) == KERN_SUCCESS,
             "no answer from the other process");
        if (port)
            *port = m.port.name;
        else if (m.port.name)
            mach_port_deallocate(mach_task_self(), m.port.name);
        return m.body;
    }
    Body expect(uint32_t op, mach_port_t* port = nullptr) const
    {
        const Body body = receive(port);
        need(body.op == op, "the other process is at another step");
        return body;
    }
    void open()
    {
        need(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &in) == KERN_SUCCESS &&
             mach_port_insert_right(mach_task_self(), in, in, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS, "a port");
    }
};
enum : uint32_t { hello = 1, handle, plane, drop, dropped, wrote, done, frame, seen };

struct Peer {
    Channel channel;
    pid_t pid = 0;
    explicit Peer(const char* role)
    {
        channel.open();
        need(mach_ports_register(mach_task_self(), &channel.in, 1) == KERN_SUCCESS, "register the port");
        setenv(roleVariable, role, 1);
        fflush(stdout);
        const int status = posix_spawn(&pid, arguments[0], nullptr, nullptr, arguments, *_NSGetEnviron());
        unsetenv(roleVariable);
        mach_port_t none = MACH_PORT_NULL;
        mach_ports_register(mach_task_self(), &none, 0);
        need(status == 0, "start the other process");
        channel.expect(hello, &channel.out);
    }
    // The peer's checks count with this process's.
    void finish()
    {
        int status = 0;
        need(waitpid(pid, &status, 0) == pid, "wait for the other process");
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the other process ended well");
        mach_port_deallocate(mach_task_self(), channel.out);
        mach_port_mod_refs(mach_task_self(), channel.in, MACH_PORT_RIGHT_RECEIVE, -1);
    }
};

Channel fromParent()
{
    mach_port_array_t ports = nullptr;
    mach_msg_type_number_t count = 0;
    need(mach_ports_lookup(mach_task_self(), &ports, &count) == KERN_SUCCESS && count && ports[0], "the parent's port");
    Channel channel;
    channel.open();
    channel.out = ports[0];
    channel.send(Body{.op = hello}, channel.in, MACH_MSG_TYPE_MAKE_SEND);
    return channel;
}

// ---- textures and their bytes

struct Format { MTLPixelFormat format; unsigned bytes; const char* name; };
constexpr Format formats[] = {
    {MTLPixelFormatR8Unorm, 1, "R8"}, {MTLPixelFormatRG8Unorm, 2, "RG8"}, {MTLPixelFormatBGRA8Unorm, 4, "BGRA8"},
    {MTLPixelFormatBGRA8Unorm_sRGB, 4, "BGRA8 sRGB"}, {MTLPixelFormatRGB10A2Unorm, 4, "RGB10A2"},
    {MTLPixelFormatBGR10A2Unorm, 4, "BGR10A2"}, {MTLPixelFormatBGR10_XR, 4, "BGR10 XR"},
    {MTLPixelFormatBGRA10_XR, 8, "BGRA10 XR"}, {MTLPixelFormatRGBA16Float, 8, "RGBA16F"},
    {MTLPixelFormatR32Float, 4, "R32F"}, {MTLPixelFormatRGBA32Float, 16, "RGBA32F"},
};
unsigned bytesOf(MTLPixelFormat format)
{
    for (const auto& row : formats)
        if (row.format == format)
            return row.bytes;
    stop("a format without a size");
    return 0;
}

MTLTextureDescriptor* describe(MTLPixelFormat format, NSUInteger width, NSUInteger height,
                               MTLStorageMode storage = MTLStorageModePrivate)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
    desc.storageMode = storage;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    return desc;
}

// Every byte depends on the seed, the row and the column; exponents stay finite so no copy may change a bit.
uint8_t byteAt(uint32_t seed, size_t x, size_t y, unsigned size)
{
    const uint32_t h = (seed * 2654435761u) ^ uint32_t(y * 40503u) ^ uint32_t(x * 2246822519u);
    return uint8_t((h >> 13) ^ (h >> 24)) & (size >= 8 || x % 4 == 3 ? 0x3f : 0xff);
}
size_t stride(size_t rowBytes) { return (rowBytes + 255) / 256 * 256; }

void finish(id<MTLCommandBuffer> commands, const char* what)
{
    [commands commit];
    [commands waitUntilCompleted];
    need(commands.status == MTLCommandBufferStatusCompleted, what);
}
void encodeWrite(id<MTLCommandBuffer> commands, id<MTLTexture> texture, uint32_t seed)
{
    const unsigned size = bytesOf(texture.pixelFormat);
    const size_t row = texture.width * size, pitch = stride(row);
    id<MTLBuffer> buffer = [device newBufferWithLength:pitch * texture.height options:MTLResourceStorageModeShared];
    auto* base = static_cast<uint8_t*>(buffer.contents);
    for (size_t y = 0; y < texture.height; ++y)
        for (size_t x = 0; x < row; ++x)
            base[y * pitch + x] = byteAt(seed, x, y, size);
    auto blit = [commands blitCommandEncoder];
    [blit copyFromBuffer:buffer sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pitch * texture.height
              sourceSize:MTLSizeMake(texture.width, texture.height, 1) toTexture:texture destinationSlice:0
        destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
}
// The rows of a linear texture in its surface, for a build without an engine.
size_t eachByte(id<MTLTexture> texture, uint32_t seed, bool writes)
{
    IOSurfaceRef surface = texture.iosurface;
    const unsigned size = bytesOf(texture.pixelFormat);
    const NSUInteger plane = texture.iosurfacePlane;
    const IOSurfaceLockOptions options = writes ? 0 : kIOSurfaceLockReadOnly;
    need(surface && IOSurfaceLock(surface, options, nullptr) == kIOReturnSuccess, "lock a texture's surface");
    auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(surface, plane));
    const size_t pitch = IOSurfaceGetBytesPerRowOfPlane(surface, plane);
    size_t bad = 0;
    for (size_t y = 0; y < texture.height; ++y)
        for (size_t x = 0; x < texture.width * size; ++x)
            if (writes)
                base[y * pitch + x] = byteAt(seed, x, y, size);
            else
                bad += base[y * pitch + x] != byteAt(seed, x, y, size);
    IOSurfaceUnlock(surface, options, nullptr);
    return bad;
}
void write(id<MTLTexture> texture, uint32_t seed)
{
    if (!engine) {
        eachByte(texture, seed, true);
        return;
    }
    auto commands = [queue commandBuffer];
    encodeWrite(commands, texture, seed);
    finish(commands, "write a texture");
}
// How many bytes of the texture are not those of this seed.
size_t wrong(id<MTLTexture> texture, uint32_t seed)
{
    if (!engine)
        return eachByte(texture, seed, false);
    const unsigned size = bytesOf(texture.pixelFormat);
    const size_t row = texture.width * size, pitch = stride(row);
    id<MTLBuffer> buffer = [device newBufferWithLength:pitch * texture.height options:MTLResourceStorageModeShared];
    std::memset(buffer.contents, 0xee, buffer.length);
    auto commands = [queue commandBuffer];
    auto blit = [commands blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(texture.width, texture.height, 1) toBuffer:buffer destinationOffset:0
      destinationBytesPerRow:pitch destinationBytesPerImage:pitch * texture.height];
    [blit endEncoding];
    finish(commands, "read a texture");
    const auto* base = static_cast<const uint8_t*>(buffer.contents);
    size_t bad = 0;
    for (size_t y = 0; y < texture.height; ++y)
        for (size_t x = 0; x < row; ++x)
            bad += base[y * pitch + x] != byteAt(seed, x, y, size);
    return bad;
}

void sendHandle(const Channel& to, id<MTLTexture> texture, uint32_t seed)
{
    MTLSharedTextureHandle* named = [texture newSharedTextureHandle];
    need(named, "a shared texture without a handle");
    HandleCoder* coder = [HandleCoder new];
    [named encodeWithCoder:coder];
    Body body{.op = handle, .format = uint32_t(texture.pixelFormat), .width = uint32_t(texture.width),
              .height = uint32_t(texture.height), .usage = uint32_t(texture.usage), .seed = seed};
    IOSurfaceRef surface = nullptr;
    for (NSString* key in coder.values) {
        id value = coder.values[key];
        if ([value isKindOfClass:IOSurface.class]) {
            surface = (__bridge IOSurfaceRef)value;
            strlcpy(body.surfaceKey, key.UTF8String, sizeof(body.surfaceKey));
        } else if ([value isKindOfClass:NSString.class]) {
            body.hasLabel = 1;
            strlcpy(body.labelKey, key.UTF8String, sizeof(body.labelKey));
            strlcpy(body.label, [value UTF8String], sizeof(body.label));
        } else {
            stop("a handle encodes something this program does not carry");
        }
    }
    need(surface, "a handle encodes no surface");
    to.send(body, IOSurfaceCreateMachPort(surface));
}
id<MTLTexture> openHandle(const Body& body, mach_port_t port)
{
    IOSurfaceRef surface = IOSurfaceLookupFromMachPort(port);
    mach_port_deallocate(mach_task_self(), port);
    need(surface, "the sent surface");
    HandleCoder* coder = [HandleCoder new];
    coder.values[@(body.surfaceKey)] = (__bridge_transfer IOSurface*)surface;
    if (body.hasLabel)
        coder.values[@(body.labelKey)] = @(body.label);
    MTLSharedTextureHandle* named = [[MTLSharedTextureHandle alloc] initWithCoder:coder];
    need(named, "decode a handle");
    return [device newSharedTextureWithHandle:named];
}
bool asSent(id<MTLTexture> texture, const Body& body)
{
    return texture && texture.pixelFormat == body.format && texture.width == body.width && texture.height == body.height &&
           texture.usage == body.usage && texture.textureType == MTLTextureType2D && !texture.iosurfacePlane;
}

// ---- formats: both directions, then only the consumer keeps the texture

constexpr unsigned widths[] = {61, 64, 257};
constexpr unsigned rows = 37;

void formatsPeer()
{
    const Channel parent = fromParent();
    uint32_t seed = 100;
    for (const auto& row : formats)
        for (const unsigned width : widths)
            @autoreleasepool {
                id<MTLTexture> texture = [device newSharedTextureWithDescriptor:describe(row.format, width, rows)];
                need(texture, "make a shared texture");
                texture.label = [NSString stringWithFormat:@"%s of %u", row.name, width];
                write(texture, ++seed);
                sendHandle(parent, texture, seed);
                parent.expect(wrote);
                check(wrong(texture, seed + 1000) == 0, std::string(row.name) + ": the maker reads what the opener wrote");
                texture = nil;
                parent.send(dropped);
            }
    parent.expect(done);
}
void formatsCase()
{
    Peer peer("formats");
    for (const auto& row : formats)
        for (const unsigned width : widths)
            @autoreleasepool {
                const std::string name = std::string(row.name) + " " + std::to_string(width);
                mach_port_t port;
                const Body body = peer.channel.expect(handle, &port);
                id<MTLTexture> texture = openHandle(body, port);
                need(texture, "open the other process's texture");
                check(asSent(texture, body), name + ": the opened texture is the one sent");
                check([texture.label isEqualToString:[NSString stringWithFormat:@"%s of %u", row.name, width]],
                      name + ": the label crosses with the handle");
                check(texture.shareable, name + ": an opened texture can be handed on");
                check(wrong(texture, body.seed) == 0, name + ": the opener reads what the maker wrote");
                write(texture, body.seed + 1000);
                peer.channel.send(wrote);
                peer.channel.expect(dropped);
                check(wrong(texture, body.seed + 1000) == 0, name + ": the image outlives the maker's texture");
            }
    peer.channel.send(done);
    peer.finish();
}

// ---- exit: the maker is gone before the opener reads, and a second one takes its place

void exitPeer()
{
    const Channel parent = fromParent();
    const uint32_t seed = parent.receive().seed;
    id<MTLTexture> texture = [device newSharedTextureWithDescriptor:describe(MTLPixelFormatBGRA8Unorm, 200, 120)];
    need(texture, "make a shared texture");
    write(texture, seed);
    sendHandle(parent, texture, seed);
}
void exitCase()
{
    std::vector<id<MTLTexture>> kept;
    for (const uint32_t generation : {1u, 2u, 3u}) {
        Peer peer("exit");
        peer.channel.send(Body{.op = hello, .seed = 5000 + generation});
        mach_port_t port;
        const Body body = peer.channel.expect(handle, &port);
        peer.finish();
        id<MTLTexture> texture = openHandle(body, port);
        need(texture, "open a texture whose maker has exited");
        check(asSent(texture, body) && wrong(texture, body.seed) == 0, "generation " + std::to_string(generation) +
              ": the image after its maker's exit");
        kept.push_back(texture);
        for (size_t i = 0; i < kept.size(); ++i)
            check(wrong(kept[i], uint32_t(5001 + i)) == 0, "generation " + std::to_string(generation) + ": image " +
                  std::to_string(i + 1) + " is still its own");
    }
}

// ---- reuse: storage made, opened and dropped over and over holds nothing back and never shows older bytes

// Direct's currentAllocatedSize leaves imported surfaces out; the surfaces it holds imported are counted instead.
NSUInteger held()
{
    return direct ? ((NSUInteger (*)(id, SEL))objc_msgSend)(device, sel_registerName("directIOSurfaceImportCacheCount")) : 0;
}
constexpr unsigned reuses = 64;
void reusePeer()
{
    const Channel parent = fromParent();
    for (unsigned i = 0; i < reuses; ++i)
        @autoreleasepool {
            id<MTLTexture> texture = [device newSharedTextureWithDescriptor:describe(MTLPixelFormatBGRA8Unorm, 128, 128)];
            need(texture, "make a shared texture");
            write(texture, 7000 + i);
            sendHandle(parent, texture, 7000 + i);
            parent.expect(dropped);
        }
}
void reuseCase()
{
    Peer peer("reuse");
    unsigned stale = 0;
    const NSUInteger before = held();
    for (unsigned i = 0; i < reuses; ++i) {
        __weak id<MTLTexture> gone;
        @autoreleasepool {
            mach_port_t port;
            const Body body = peer.channel.expect(handle, &port);
            id<MTLTexture> texture = openHandle(body, port);
            need(texture, "open a texture of a later round");
            stale += wrong(texture, body.seed) != 0;
            gone = texture;
        }
        check(!gone, "an opened texture is released when it is dropped");
        peer.channel.send(dropped);
    }
    peer.finish();
    check(stale == 0, std::to_string(stale) + " of " + std::to_string(reuses) + " rounds showed other bytes");
    check(held() == before, "dropped textures leave no surface imported");
}

// ---- frames: the writer hands over at Scheduled, the reader reads at once

constexpr unsigned streamed = 600, images = 3;
void framesPeer()
{
    const Channel parent = fromParent();
    id<MTLTexture> ring[images];
    for (auto& texture : ring) {
        mach_port_t port;
        const Body body = parent.expect(handle, &port);
        texture = openHandle(body, port);
        need(texture, "open a stream's texture");
    }
    parent.send(seen);
    for (unsigned i = 0; i < streamed; ++i)
        @autoreleasepool {
            const Body body = parent.expect(frame);
            parent.send(Body{.op = seen, .seed = uint32_t(wrong(ring[i % images], body.seed))});
        }
}
void framesCase()
{
    Peer peer("frames");
    id<MTLTexture> ring[images];
    for (auto& texture : ring) {
        texture = [device newSharedTextureWithDescriptor:describe(MTLPixelFormatBGRA8Unorm, 256, 256)];
        need(texture, "make a stream's texture");
        sendHandle(peer.channel, texture, 0);
    }
    peer.channel.expect(seen);
    std::vector<double> times;
    unsigned stale = 0, raced = 0;
    for (unsigned i = 0; i < streamed; ++i)
        @autoreleasepool {
            auto commands = [queue commandBuffer];
            encodeWrite(commands, ring[i % images], 9000 + i);
            const auto start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            [commands commit];
            [commands waitUntilScheduled];
            raced += commands.status < MTLCommandBufferStatusCompleted;
            peer.channel.send(Body{.op = frame, .seed = 9000 + i});
            stale += peer.channel.expect(seen).seed != 0;
            times.push_back(double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000);
            [commands waitUntilCompleted];
        }
    peer.finish();
    std::sort(times.begin(), times.end());
    check(stale == 0, std::to_string(stale) + " of " + std::to_string(streamed) + " frames were stale");
    printf("frames %u, stale %u, handed over before completion %u; commit to answer us: p50 %.0f p95 %.0f p99 %.0f max %.0f\n",
           streamed, stale, raced, times[streamed / 2], times[streamed * 95 / 100], times[streamed * 99 / 100], times.back());
}

// ---- planes: an ordinary video surface, given as a surface; each process imports each plane

struct Video { OSType code; MTLPixelFormat planes[2]; const char* name; };
constexpr Video videos[] = {
    {'420v', {MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm}, "420v"},
    {'420f', {MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm}, "420f"},
};
IOSurfaceRef videoSurface(OSType code, NSDictionary* more = nil)
{
    const size_t lumaPitch = 128, chromaAt = lumaPitch * 64;
    NSMutableDictionary* properties = [@{
        (id)kIOSurfaceWidth: @96, (id)kIOSurfaceHeight: @64, (id)kIOSurfacePixelFormat: @(code), (id)kIOSurfaceAllocSize: @16384,
        (id)kIOSurfacePlaneInfo: @[
            @{(id)kIOSurfacePlaneWidth: @96, (id)kIOSurfacePlaneHeight: @64, (id)kIOSurfacePlaneBytesPerElement: @1,
              (id)kIOSurfacePlaneBytesPerRow: @(lumaPitch), (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(chromaAt)},
            @{(id)kIOSurfacePlaneWidth: @48, (id)kIOSurfacePlaneHeight: @32, (id)kIOSurfacePlaneBytesPerElement: @2,
              (id)kIOSurfacePlaneBytesPerRow: @(lumaPitch), (id)kIOSurfacePlaneOffset: @(chromaAt),
              (id)kIOSurfacePlaneSize: @(lumaPitch * 32)}],
    } mutableCopy];
    [properties addEntriesFromDictionary:more ?: @{}];
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    need(surface, "a video surface");
    return surface;
}
id<MTLTexture> planeTexture(IOSurfaceRef surface, const Video& video, unsigned plane)
{
    auto* desc = describe(video.planes[plane], IOSurfaceGetWidthOfPlane(surface, plane),
                          IOSurfaceGetHeightOfPlane(surface, plane), MTLStorageModeShared);
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc iosurface:surface plane:plane];
    need(texture, "a texture of a video plane");
    return texture;
}
void fillPlanes(IOSurfaceRef surface, const Video& video, uint32_t seed)
{
    need(IOSurfaceLock(surface, 0, nullptr) == kIOReturnSuccess, "lock a video surface");
    for (unsigned plane = 0; plane < 2; ++plane) {
        const unsigned size = bytesOf(video.planes[plane]);
        auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(surface, plane));
        for (size_t y = 0; y < IOSurfaceGetHeightOfPlane(surface, plane); ++y)
            for (size_t x = 0; x < IOSurfaceGetWidthOfPlane(surface, plane) * size; ++x)
                base[y * IOSurfaceGetBytesPerRowOfPlane(surface, plane) + x] = byteAt(seed + plane, x, y, size);
    }
    IOSurfaceUnlock(surface, 0, nullptr);
}
void planesPeer()
{
    const Channel parent = fromParent();
    for (const auto& video : videos) {
        IOSurfaceRef surface = videoSurface(video.code);
        fillPlanes(surface, video, 300);
        parent.send(Body{.op = plane}, IOSurfaceCreateMachPort(surface));
        parent.expect(wrote);
        check(wrong(planeTexture(surface, video, 1), 401) == 0, std::string(video.name) + ": the opener's second plane");
        check(wrong(planeTexture(surface, video, 0), 300) == 0, std::string(video.name) + ": its first plane is untouched");
        CFRelease(surface);
    }
}
void planesCase()
{
    Peer peer("planes");
    for (const auto& video : videos) {
        mach_port_t port;
        peer.channel.expect(plane, &port);
        IOSurfaceRef surface = IOSurfaceLookupFromMachPort(port);
        mach_port_deallocate(mach_task_self(), port);
        need(surface, "the sent video surface");
        for (unsigned i = 0; i < 2; ++i)
            check(wrong(planeTexture(surface, video, i), 300 + i) == 0, std::string(video.name) + ": plane " + std::to_string(i));
        write(planeTexture(surface, video, 1), 401);
        peer.channel.send(wrote);
        CFRelease(surface);
    }
    peer.finish();
}

// ---- identity: a texture says it is shareable, gives a handle, and is what its handle opens: all three or none

IOSurfaceRef surfaceOf(id<MTLTexture> texture)
{
    MTLSharedTextureHandle* named = [texture newSharedTextureHandle];
    return named ? ((IOSurfaceRef (*)(id, SEL))objc_msgSend)(named, sel_registerName("ioSurface")) : nullptr;
}
bool sameImage(id<MTLTexture> a, id<MTLTexture> b)
{
    const auto x = a.swizzle, y = b.swizzle;
    return a && b && a.pixelFormat == b.pixelFormat && a.textureType == b.textureType && a.width == b.width &&
           a.height == b.height && a.iosurfacePlane == b.iosurfacePlane && !std::memcmp(&x, &y, sizeof(x));
}
void identity(const char* shape, id<MTLTexture> texture, bool wanted)
{
    need(texture, shape);
    const bool shareable = texture.shareable;
    MTLSharedTextureHandle* named = [texture newSharedTextureHandle];
    const char* opens = "-";
    bool same = !named;
    if (named) {
        // Metal's opener reads the owner from the surface and does not survive its absence.
        IOSurfaceRef surface = surfaceOf(texture);
        NSDictionary* made = CFBridgingRelease(IOSurfaceCopyValue(surface, CFSTR("CreationProperties")));
        if (!made[@"kMetalRegistryID"]) {
            opens = "no owner to open it";
        } else {
            id<MTLTexture> opened = [device newSharedTextureWithHandle:named];
            same = sameImage(texture, opened);
            opens = !opened ? "nothing" : same ? "itself" : "ANOTHER IMAGE";
        }
    }
    const bool agreed = shareable == (named != nil) && same;
    printf("  %-34s shareable %d handle %d opens %s\n", shape, shareable, named != nil, opens);
    if (direct) {
        check(agreed, std::string(shape) + ": shareable, handle and opened image agree");
        check((named != nil) == wanted, std::string(shape) + (wanted ? ": has a handle" : ": has no handle"));
    } else {
        reference += !agreed;
    }
}
void identityCase()
{
    auto* desc = describe(MTLPixelFormatBGRA8Unorm, 61, 37);
    id<MTLTexture> shared = [device newSharedTextureWithDescriptor:desc];
    need(shared, "make a shared texture");
    const auto view = [&](MTLPixelFormat format, MTLTextureType type, MTLTextureSwizzleChannels swizzle) {
        return [shared newTextureViewWithPixelFormat:format textureType:type levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)
                                             swizzle:swizzle];
    };
    const auto plain = MTLTextureSwizzleChannelsDefault;
    const auto swapped = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed,
                                                       MTLTextureSwizzleAlpha);
    identity("shared texture", shared, true);
    identity("view, same image", view(MTLPixelFormatBGRA8Unorm, MTLTextureType2D, plain), true);
    identity("view, sRGB", view(MTLPixelFormatBGRA8Unorm_sRGB, MTLTextureType2D, plain), false);
    identity("view, R32Uint", view(MTLPixelFormatR32Uint, MTLTextureType2D, plain), false);
    identity("view, swizzled", view(MTLPixelFormatBGRA8Unorm, MTLTextureType2D, swapped), false);
    identity("view, array", view(MTLPixelFormatBGRA8Unorm, MTLTextureType2DArray, plain), false);
    auto* swizzled = describe(MTLPixelFormatBGRA8Unorm, 61, 37);
    swizzled.swizzle = swapped;
    id<MTLTexture> turned = [device newSharedTextureWithDescriptor:swizzled];
    const auto kept = turned.swizzle;
    check(!std::memcmp(&kept, &swapped, sizeof(kept)), "a shared texture has the swizzle of its descriptor");
    identity("shared texture, swizzled", turned, true);

    // Other textures of a shared texture's surface.
    IOSurfaceRef surface = surfaceOf(shared);
    const auto over = [&](MTLPixelFormat format, NSUInteger width, NSUInteger height) {
        return [device newTextureWithDescriptor:describe(format, width, height, MTLStorageModeShared) iosurface:surface plane:0];
    };
    if (direct) {   // The reference's shared surfaces have a layout only its own opener knows.
        identity("import, same image", over(MTLPixelFormatBGRA8Unorm, 61, 37), true);
        identity("import, sRGB", over(MTLPixelFormatBGRA8Unorm_sRGB, 61, 37), false);
        identity("import, smaller", over(MTLPixelFormatBGRA8Unorm, 32, 32), false);
    }
    identity("private texture", [device newTextureWithDescriptor:describe(MTLPixelFormatBGRA8Unorm, 64, 64)], false);

    // Surfaces Metal did not make, without and with an owner's name on them.
    for (NSDictionary* more in @[@{}, @{@"kMetalRegistryID": @(device.registryID)}]) {
        const std::string owner = more.count ? "owned " : "ordinary ";
        IOSurfaceRef video = videoSurface('420v', more);
        for (unsigned i = 0; i < 2; ++i)
            identity((owner + "420v plane " + std::to_string(i)).c_str(), planeTexture(video, videos[0], i), false);
        CFRelease(video);
    }
    // A surface recorded as its first plane: a handle of the second would show luma as chroma.
    NSMutableDictionary* record = [NSMutableDictionary new];
    NSDictionary* made = CFBridgingRelease(IOSurfaceCopyValue(surfaceOf([device newSharedTextureWithDescriptor:
        describe(MTLPixelFormatR8Unorm, 96, 64)]), CFSTR("CreationProperties")));
    for (NSString* key in made)
        if ([key hasPrefix:@"kMetal"])
            record[key] = made[key];
    IOSurfaceRef recorded = videoSurface('420v', record);
    fillPlanes(recorded, videos[0], 300);
    identity("recorded 420v plane 0", planeTexture(recorded, videos[0], 0), true);
    identity("recorded 420v plane 1", planeTexture(recorded, videos[0], 1), false);
    CFRelease(recorded);
}

// ---- devices

template<class Fn> Fn symbol(const char* name)
{
    auto* found = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, name));
    need(found, name);
    return found;
}
// A handle finds its device by the registry ID in the surface, among the system's: a device that is not
// one of them answers with the ID of this Mac's.
uint64_t systemID()
{
    static const uint64_t found = MTLCreateSystemDefaultDevice().registryID;
    need(found, "this Mac has no Metal device for a handle to name");
    return found;
}
void openBundle(const char* bundle)
{
    unsetenv("NMB_DEVICE_BASE_NSOBJECT");
    need(symbol<decltype(&dmHostSetup)>("dmHostSetup")(DirectHostMode::native, 0, false), "set up the mock kernel");
    NSString* executable = [@(bundle) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    need(dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW), dlerror());
    device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:hostService];
    need(device, "open the bundle");
    static uint64_t system = systemID();
    Method method = class_getInstanceMethod(object_getClass(device), @selector(registryID));
    class_replaceMethod(object_getClass(device), @selector(registryID),
                        imp_implementationWithBlock(^uint64_t(id) { return system; }), method_getTypeEncoding(method));
}

struct Case { const char* name; void (*run)(); void (*peer)(); };
constexpr Case cases[] = {
    {"identity", identityCase, nullptr}, {"formats", formatsCase, formatsPeer}, {"exit", exitCase, exitPeer},
    {"reuse", reuseCase, reusePeer}, {"planes", planesCase, planesPeer}, {"frames", framesCase, framesPeer},
};

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        setvbuf(stdout, nullptr, _IOLBF, 0);
        arguments = argv;
        std::vector<std::string> chosen;
        const char* bundle = nullptr;
        for (int i = 1; i < argc; ++i)
            if (!std::strcmp(argv[i], "--bundle") && i + 1 < argc)
                bundle = argv[++i];
            else
                chosen.push_back(argv[i]);
        if (bundle)
            openBundle(bundle);
        else
#ifdef SHARE_FIXTURE
            device = openFixture(systemID());
#else
            device = MTLCreateSystemDefaultDevice();
#endif
        need(device, "no Metal device");
        direct = !std::strncmp(device.name.UTF8String, "Piano", 5);
        if (engine)
            queue = [device newCommandQueue];
        if (const char* role = getenv(roleVariable)) {
            for (const auto& entry : cases)
                if (!std::strcmp(entry.name, role))
                    entry.peer();
            fflush(stdout);
            _exit(failures ? 1 : 0);
        }
        printf("device %s\n", device.name.UTF8String);
        for (const auto& name : chosen)
            need(std::any_of(std::begin(cases), std::end(cases), [&](const Case& c) { return name == c.name; }), "unknown case");
        for (const auto& entry : cases) {
            if (!chosen.empty() && std::find(chosen.begin(), chosen.end(), entry.name) == chosen.end())
                continue;
            if (!engine && entry.run == framesCase) {
                puts("SKIP frames: no engine in this build");
                continue;
            }
            const unsigned ran = checks, bad = failures;
            @autoreleasepool { entry.run(); }
            if (checks == ran)
                printf("RECORDED %s\n", entry.name);
            else
                printf("%s %s: %u of %u\n", failures == bad ? "PASS" : "FAIL", entry.name, checks - ran - (failures - bad), checks - ran);
        }
        if (!direct)
            printf("shapes whose answers do not agree on this device: %u\n", reference);
        printf("%u checks, %u failed\n", checks, failures);
        return failures ? 1 : 0;
    }
}
