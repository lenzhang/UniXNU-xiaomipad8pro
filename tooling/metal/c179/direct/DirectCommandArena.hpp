/* SPDX-License-Identifier: MIT */
// One command buffer's recorded commands: a bump allocator released when the buffer retires.
//
// A render encoder records each Metal call as a typed entry here (DirectRender.inc) instead of a
// copied block in an array: one allocation per chunk instead of one per command, and one
// release at retirement instead of a block dispose per command. The allocator, its chunk sizes and
// the process pool are BumpArena's (render/BumpArena.hpp). The objects an entry names are retained
// once by hold() and released when the arena is destroyed: no entry outlives them, retained
// command buffer or not. The same cache says what the command buffer already recorded about a held
// object, so WindowServer's few hundred binds of the same few resources track each one once.
#pragma once

#include "render/BumpArena.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <array>
#include <span>
#include <vector>

namespace piano::direct {

class DirectCommandArena : public a830::render::BumpArena {
public:
    struct Stats : BumpArena::Stats {
        size_t held = 0;
    };

    DirectCommandArena() : BumpArena(kind()) {}
    DirectCommandArena(const DirectCommandArena&) = delete;
    DirectCommandArena& operator=(const DirectCommandArena&) = delete;

    ~DirectCommandArena()
    {
        destroy_objects();   // while the objects they name are still held
        for (CFTypeRef object : held_)
            CFRelease(object);
    }

    // A held object and what is known about it: the lowest offset from which its storage is in the
    // command buffer's accesses (`from`), as a write or a read, and the last render encoder that
    // compared its storage from `testedFrom` on with its attachments. The object is held, so its
    // address names no other object while the arena lives. An evicted object starts again.
    struct Held {
        CFTypeRef object = nullptr;
        uint64_t from = UINT64_MAX;
        uint64_t testedFrom = UINT64_MAX;
        uint64_t testedBy = 0;
        bool write = false;

        bool covers(uint64_t offset, bool writes) const { return from <= offset && (write || !writes); }
        // [offset, end of the storage) is tracked now.
        void track(uint64_t offset, bool writes)
        {
            if (writes && !write)
                from = offset;
            else if (writes == write && offset < from)
                from = offset;
            write |= writes;
        }
        // Whether this encoder has not compared the storage from `offset` on yet; a comparison to its
        // end (`rest`) is noted.
        bool untested(uint64_t encoder, uint64_t offset, bool rest)
        {
            if (testedBy == encoder && testedFrom <= offset)
                return false;
            if (rest) {
                testedBy = encoder;
                testedFrom = offset;
            }
            return true;
        }
    };

    // Keeps `object` (not null) alive until the arena is destroyed. Each object is retained once
    // while it stays in the recent-object cache; a repeat after eviction retains it again (and
    // releases it again), never fewer times. The reference is valid until the next hold.
    Held& hold(CFTypeRef object)
    {
        auto& slot = recent_[(reinterpret_cast<uintptr_t>(object) >> 4) & (recent_.size() - 1)];
        if (slot.object != object) {
            held_.push_back(object);
            CFRetain(object);
            slot = {.object = object};
        }
        return slot;
    }
    std::span<const CFTypeRef> held() const { return held_; }

    Stats stats() const { return {BumpArena::stats(), held_.size()}; }

    // What the last destroyed arena used: the first chunk size of the next one.
    static std::atomic<size_t>& last_use() { return kind().last_use; }

    // Process totals (the frontend's 10 s effect line).
    static Totals totals() { return kind().totals(); }

private:
    static Kind& kind()
    {
        [[clang::no_destroy]] static Kind value;
        return value;
    }

    std::array<Held, 64> recent_{};
    std::vector<CFTypeRef> held_;
};

} // namespace piano::direct
