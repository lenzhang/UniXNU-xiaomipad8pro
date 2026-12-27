/* SPDX-License-Identifier: MIT */
// The real frontend without an engine: its device, texture layouts, surface imports and handles over
// plain memory, with Metal's own shared texture methods above it. Any other engine call ends the test.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"

extern "C" void piano_render_set_metal_residency_stats(decltype(&directMetalResidencyStats)) {}
thread_local render::RenderResidencyScope* render::RenderResidencyScope::active_ = nullptr;
bool render::RuntimeTrace::any_heap_capturing() { return false; }

namespace piano::a830::render {
namespace detail {
struct Allocation {
    std::span<std::byte> bytes;
    void* owner;
    void (*release)(void*);
    ~Allocation()
    {
        if (release)
            release(owner);
        else
            std::free(bytes.data());
    }
};
struct Device {
    static RenderBuffer import(std::span<std::byte> bytes, void* owner, void (*release)(void*))
    {
        return RenderBuffer(std::make_shared<Allocation>(bytes, owner, release));
    }
};
} // namespace detail
uint64_t RenderBuffer::size() const noexcept { return allocation_ ? allocation_->bytes.size() : 0; }
uint64_t RenderBuffer::gpu_address() const noexcept { return allocation_ ? uint64_t(allocation_->bytes.data()) : 0; }
std::span<std::byte> RenderBuffer::contents() const noexcept
{
    return allocation_ ? allocation_->bytes : std::span<std::byte>();
}
// No kernel: the display presenter asks for a mode when the device opens, and is told there is none.
struct NoKernel : a830::detail::Transport {
    IOReturn call(unsigned, const void*, size_t, void*, size_t*) override { return kIOReturnUnsupported; }
    IOReturn map_cpu(unsigned, bool, uintptr_t&, size_t&) override { return kIOReturnUnsupported; }
    IOReturn unmap_cpu(unsigned, uintptr_t) override { return kIOReturnUnsupported; }
};
MetalBackend::MetalBackend(mach_port_t) : transport(std::make_shared<NoKernel>()) {}
MetalBackend::~MetalBackend() {}
} // namespace piano::a830::render

struct piano_render_buffer { render::RenderBuffer value; };
render::RenderBuffer render::unwrap(const piano_render_buffer* buffer)
{
    return buffer ? buffer->value : render::RenderBuffer{};
}
extern "C" int piano_render_buffer_import(piano_render_engine*, void* pages, size_t bytes, uint8_t, uint64_t, void* owner,
                                          void (*retain)(void*), void (*release)(void*), piano_render_buffer** out)
{
    retain(owner);
    *out = new piano_render_buffer{render::detail::Device::import({static_cast<std::byte*>(pages), bytes}, owner, release)};
    return PIANO_RENDER_OK;
}
extern "C" void piano_render_buffer_destroy(piano_render_buffer* buffer) { delete buffer; }
extern "C" int piano_render_buffer_allocate(piano_render_engine*, size_t bytes, piano_render_buffer** out)
{
    *out = new piano_render_buffer{render::detail::Device::import({static_cast<std::byte*>(std::calloc(1, bytes)), bytes},
                                                                  nullptr, nullptr)};
    return PIANO_RENDER_OK;
}

id<MTLDevice> openFixture(uint64_t registryID)
{
    return native_bridge_metal_open_direct(1, registryID);
}
