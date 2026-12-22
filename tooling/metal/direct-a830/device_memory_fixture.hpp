/* SPDX-License-Identifier: MIT */
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace piano::a830 {

// Client memory for tests of CPU copies: the pages of a cache-inhibited IOSurface with an unmapped page right behind
// them. The host maps them as Device memory, as the tablet does with a real-time drawable: an unaligned access faults,
// and so does any access past the end. The fixture itself uses single bytes, which are aligned everywhere.
class GuardedDeviceMemory {
    IOSurfaceRef surface = nullptr;
    std::byte* pages = nullptr;
    size_t bytes;

public:
    explicit GuardedDeviceMemory(size_t count = 1) : bytes(count * size_t(getpagesize()))
    {
        const int32_t row = int32_t(bytes), one = 1, mode = kIOSurfaceMapInhibitCache;
        const void* keys[]{kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfaceBytesPerRow, kIOSurfaceCacheMode};
        const int32_t* numbers[]{&row, &one, &one, &row, &mode};
        const void* values[5];
        for (int i = 0; i < 5; ++i) values[i] = CFNumberCreate(nullptr, kCFNumberSInt32Type, numbers[i]);
        auto properties = CFDictionaryCreate(nullptr, keys, values, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        for (auto value : values) CFRelease(value);
        surface = IOSurfaceCreate(properties);
        CFRelease(properties);
        // A second mapping of the surface's pages, placed in front of a page that stays without access.
        auto* room = mmap(nullptr, bytes + size_t(getpagesize()), PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
        auto address = reinterpret_cast<mach_vm_address_t>(room);
        vm_prot_t now = 0, most = 0;
        if (!surface || room == MAP_FAILED ||
            mach_vm_remap(mach_task_self(), &address, bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                          reinterpret_cast<mach_vm_address_t>(IOSurfaceGetBaseAddress(surface)), false, &now, &most, VM_INHERIT_NONE))
            throw std::runtime_error("map a cache-inhibited IOSurface in front of a guard page");
        pages = static_cast<std::byte*>(room);
    }
    ~GuardedDeviceMemory()
    {
        munmap(pages, bytes + size_t(getpagesize()));
        CFRelease(surface);
    }
    GuardedDeviceMemory(const GuardedDeviceMemory&) = delete;

    std::byte* begin() const { return pages; }
    std::byte* end() const { return pages + bytes; } // The guard page.

    static void put(std::byte* to, std::span<const std::byte> from)
    {
        for (size_t i = 0; i < from.size(); ++i) reinterpret_cast<volatile uint8_t*>(to)[i] = uint8_t(from[i]);
    }
    static std::vector<std::byte> get(const std::byte* from, size_t count)
    {
        std::vector<std::byte> out(count);
        for (size_t i = 0; i < count; ++i) out[i] = std::byte(reinterpret_cast<const volatile uint8_t*>(from)[i]);
        return out;
    }
    // Puts `from` so that it ends `gap` bytes before the guard page, and returns where it starts.
    std::byte* put_last(std::span<const std::byte> from, size_t gap = 0) const
    {
        auto* start = end() - gap - from.size();
        put(start, from);
        return start;
    }
};

} // namespace piano::a830
