/* SPDX-License-Identifier: MIT */
// One command buffer's recorded commands: a bump allocator released when the buffer retires.
//
// A render encoder records each Metal call as a typed entry here (DirectRender.inc) instead of a
// copied block in an array: one allocation per chunk instead of one per command, and one
// release at retirement instead of a block dispose per command. The allocator, its chunk sizes and
// the process pool are BumpArena's (render/BumpArena.hpp). The objects an entry names are retained
// once by hold() and released when the arena is destroyed: no entry outlives them, retained
// command buffer or not.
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

    // Keeps `object` (not null) alive until the arena is destroyed. Each object is retained once
    // while it stays in the recent-object cache; a repeat after eviction retains it again (and
    // releases it again), never fewer times.
    void hold(CFTypeRef object)
    {
        auto& slot = recent_[(reinterpret_cast<uintptr_t>(object) >> 4) & (recent_.size() - 1)];
        if (slot == object)
            return;
        held_.push_back(object);
        CFRetain(object);
        slot = object;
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

    std::array<CFTypeRef, 64> recent_{};
    std::vector<CFTypeRef> held_;
};

} // namespace piano::direct
