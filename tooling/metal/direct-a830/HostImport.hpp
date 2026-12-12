/* SPDX-License-Identifier: MIT */
#pragma once

#include <libkern/OSCacheControl.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace piano::a830::detail {

// BoImport and VA reservations use whole GPU pages. Only the logical range
// belongs to the caller, including when it shares a cache line with a neighbor.
struct HostImport {
    static constexpr size_t page = 4096;
    static constexpr size_t line = 64;

    HostImport(void* pointer, size_t length, size_t maximum, bool coherent)
        : logical(static_cast<std::byte*>(pointer)), bytes(length), coherent(coherent)
    {
        const auto start = reinterpret_cast<uintptr_t>(pointer);
        if (!start || !bytes || bytes > UINTPTR_MAX - start ||
            start + bytes > UINTPTR_MAX - (page - 1))
            throw std::invalid_argument("invalid host buffer range");
        head = start % page;
        mapped = (bytes + head + page - 1) & ~(page - 1);
        if (mapped > maximum)
            throw std::invalid_argument("rounded host import exceeds the BO limit");
        base = start - head;

        // Without snooping, even a clean+invalidate after DMA can write back
        // stale GPU bytes when an adjacent CPU allocation dirties the line.
        // Isolate those transfers on private pages, preserving the byte offset.
        if (!coherent && (start % line || bytes % line)) {
            void* storage = nullptr;
            if (posix_memalign(&storage, page, mapped))
                throw std::bad_alloc();
            staging.reset(storage);
            base = reinterpret_cast<uintptr_t>(storage);
        }
    }

    void sync(bool acquire) const
    {
        if (coherent) {
            __asm__ volatile("dmb osh" ::: "memory");
            return;
        }
        auto* gpu = reinterpret_cast<std::byte*>(base + head);
        if (staging && !acquire)
            std::memcpy(gpu, logical, bytes);
        sys_dcache_flush(gpu, bytes);
        if (staging && acquire)
            std::memcpy(logical, gpu, bytes);
    }

    std::byte* logical;
    size_t bytes;
    bool coherent;
    uintptr_t base;
    size_t head, mapped;
    std::unique_ptr<void, decltype(&std::free)> staging{nullptr, std::free};
};

} // namespace piano::a830::detail
