/* SPDX-License-Identifier: MIT */
#pragma once

#include "MappedCopy.hpp"
#include <libkern/OSCacheControl.h>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <stdexcept>

namespace piano::a830::detail {

// BoImport and VA reservations use whole GPU pages. Only the logical range
// belongs to the caller, including when it shares a cache line with a neighbor.
struct HostImport {
    static constexpr size_t page = 4096;
    static constexpr size_t line = 64;

    HostImport(void* pointer, size_t length, size_t maximum, bool coherent, bool linear_image = false)
        : logical(static_cast<std::byte*>(pointer)), bytes(length), coherent(coherent)
    {
        const auto start = reinterpret_cast<uintptr_t>(pointer);
        if (!start || !bytes || bytes > UINTPTR_MAX - start ||
            start + bytes > UINTPTR_MAX - (page - 1))
            throw std::invalid_argument("invalid host buffer range");
        // A linear image descriptor cannot encode the low six address bits.
        // A byte-addressable buffer always preserves the caller's page offset.
        const bool realign = linear_image && start % line;
        head = realign ? 0 : start % page;
        mapped = (bytes + head + page - 1) & ~(page - 1);
        if (mapped > maximum)
            throw std::invalid_argument("rounded host import exceeds the BO limit");
        base = start - head;

        // Without snooping, even a clean+invalidate after DMA can write back
        // stale GPU bytes when an adjacent CPU allocation dirties the line.
        // Isolate those transfers on private pages, preserving the byte offset.
        if (realign || (!coherent && (start % line || bytes % line))) {
            void* storage = nullptr;
            if (posix_memalign(&storage, page, mapped))
                throw std::bad_alloc();
            staging.reset(storage);
            base = reinterpret_cast<uintptr_t>(storage);
        }
    }

    void sync(bool acquire) const
    {
        auto* gpu = reinterpret_cast<std::byte*>(base + head);
        // With staging, base is our posix_memalign copy (ordinary) and logical is the app's pointer, which can be
        // Device memory (an unaligned import of a surface). Without staging there is no copy at all.
        if (staging && !acquire)
            copy_from_mapped(gpu, logical, bytes);
        if (coherent)
            __asm__ volatile("dmb osh" ::: "memory");
        else
            sys_dcache_flush(gpu, bytes);
        if (staging && acquire)
            copy_to_mapped(logical, gpu, bytes);
    }

    // The GPU's bytes reach the caller's pages only in sync(true), after retirement: a kernel
    // fence on the job does not make them visible to another CPU reader.
    bool needs_acquire() const { return staging || !coherent; }

    std::byte* logical;
    size_t bytes;
    bool coherent;
    uintptr_t base;
    size_t head, mapped;
    std::unique_ptr<void, decltype(&std::free)> staging{nullptr, std::free};
};

} // namespace piano::a830::detail
