/* SPDX-License-Identifier: MIT */
#include <chrono>
#include <list>
#include <mach/mach_vm.h>
#include <mach/vm_purgable.h>

class DirectNoCopyImports {
    using Clock = std::chrono::steady_clock;
    static constexpr size_t entryLimit = 16;
    static constexpr size_t byteLimit = 32 * 1024 * 1024;
    static constexpr auto idleLimit = std::chrono::milliseconds(250);

    struct MemoryEntry {
        mach_port_t port = MACH_PORT_NULL;
        ~MemoryEntry() { if (port) mach_port_deallocate(mach_task_self(), port); }
    };

    struct Entry {
        uintptr_t address;
        size_t length, wiredBytes;
        std::shared_ptr<MemoryEntry> memory;
        BufferHandle buffer;
        Clock::time_point expires;
    };

public:
    template<class Import>
    BufferHandle get(void* pages, size_t length, Import import)
    {
        const auto address = reinterpret_cast<uintptr_t>(pages);
        // Only share direct mappings. Direct's unaligned imports may have private staging bytes.
        if (address % 64 || length % 64 || address + length > UINTPTR_MAX - (vm_page_size - 1))
            return {};
        const auto base = address & ~(vm_page_size - 1);
        const auto end = (address + length + vm_page_size - 1) & ~(vm_page_size - 1);
        const size_t bytes = end - base;
        if (bytes > byteLimit)
            return {};

        std::lock_guard lock(mutex_);
        if (closed_)
            return {};
        auto found = std::ranges::find_if(entries_, [&](const Entry& entry) {
            return entry.address == address && entry.length == length;
        });

        // XNU returns the parent send right only for an exact VM object, offset and extent match.
        // The named entry keeps the object alive even if the caller unmaps this virtual address.
        const auto parent = found == entries_.end() ? MACH_PORT_NULL : found->memory->port;
        MemoryEntry candidate;
        if (!name(candidate, base, bytes, parent)) {
            if (found != entries_.end())
                erase(found);
            return {};
        }
        if (found != entries_.end()) {
            if (candidate.port == parent) {
                found->expires = Clock::now() + idleLimit;
                entries_.splice(entries_.begin(), entries_, found);
                return entries_.front().buffer;
            }
            erase(found);
        }

        // Purgeable objects can change contents while retaining their VM identity. Keep their
        // existing import lifetime, including while they are nonvolatile.
        int state = 0;
        if (mach_vm_purgable_control(mach_task_self(), base, VM_PURGABLE_GET_STATE, &state) != KERN_INVALID_ARGUMENT)
            return {};

        // Some mappings can be named but XNU cannot reuse the exact entry (for example, a
        // nonzero object offset). Detect those before paying for an import.
        if (!matches(candidate, base, bytes))
            return {};

        while (entries_.size() >= entryLimit || bytes > byteLimit - wiredBytes_)
            erase(std::prev(entries_.end()));
        auto memory = std::make_shared<MemoryEntry>();
        memory->port = std::exchange(candidate.port, MACH_PORT_NULL);
        // Cache ownership covers the VM entry only. Metal deallocators run outside this lock.
        auto buffer = import(memory);
        if (!matches(*memory, base, bytes))
            return {};
        entries_.push_front({address, length, bytes, std::move(memory), buffer, Clock::now() + idleLimit});
        wiredBytes_ += bytes;
        if (!cleanupScheduled_)
            scheduleCleanup(entries_.back().expires);
        return buffer;
    }

    void invalidate(const std::weak_ptr<piano_render_buffer>& buffer)
    {
        std::lock_guard lock(mutex_);
        const auto found = std::ranges::find_if(entries_, [&](const Entry& entry) {
            return !entry.buffer.owner_before(buffer) && !buffer.owner_before(entry.buffer);
        });
        if (found != entries_.end())
            erase(found);
    }

    void close()
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        entries_.clear();
        wiredBytes_ = 0;
    }

private:
    static bool name(MemoryEntry& entry, uintptr_t base, size_t bytes, mach_port_t parent)
    {
        memory_object_size_t extent = bytes;
        constexpr auto flags = VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_NAMED_REUSE;
        return mach_make_memory_entry_64(mach_task_self(), &extent, base, flags, &entry.port, parent) == KERN_SUCCESS &&
               entry.port && extent == bytes;
    }

    static bool matches(const MemoryEntry& entry, uintptr_t base, size_t bytes)
    {
        MemoryEntry current;
        return name(current, base, bytes, entry.port) && current.port == entry.port;
    }

    void erase(std::list<Entry>::iterator entry)
    {
        wiredBytes_ -= entry->wiredBytes;
        entries_.erase(entry);
    }

    // The Direct device owns this cache for the process lifetime. A single one-shot releases
    // idle imports even when no caller returns to an address unmapped without a Metal deallocator.
    void scheduleCleanup(Clock::time_point deadline)
    {
        cleanupScheduled_ = true;
        const auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            std::lock_guard lock(mutex_);
            cleanupScheduled_ = false;
            const auto now = Clock::now();
            while (!entries_.empty() && entries_.back().expires <= now)
                erase(std::prev(entries_.end()));
            if (!entries_.empty())
                scheduleCleanup(entries_.back().expires);
        });
    }

    std::mutex mutex_;
    std::list<Entry> entries_;
    size_t wiredBytes_ = 0;
    bool cleanupScheduled_ = false, closed_ = false;
};
