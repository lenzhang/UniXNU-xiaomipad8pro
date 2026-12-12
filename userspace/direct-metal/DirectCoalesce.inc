/* SPDX-License-Identifier: MIT */
#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <string_view>

namespace direct_coalesce {

constexpr uint64_t add(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

constexpr uint64_t multiply(uint64_t a, uint32_t b)
{
    return b && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}

using Size = std::array<uint32_t, 3>;

struct Work {
    uint64_t dispatch_count = 0;
    uint64_t estimated_threads = 0;
    uint64_t regions = 0;

    void append(const Work& other)
    {
        dispatch_count = add(dispatch_count, other.dispatch_count);
        estimated_threads = add(estimated_threads, other.estimated_threads);
        regions = add(regions, other.regions);
    }

    void record(Size grid, Size local, bool threads, bool indirect)
    {
        // The indirect grid can be produced by an earlier GPU operation.
        // Never map it on the host or count its placeholder as one group.
        uint64_t count = 1, boxes = 1;
        for (unsigned i = 0; i < 3; ++i) {
            if (!indirect && !grid[i])
                return;
            count = multiply(count, grid[i]);
            if (!threads)
                count = multiply(count, local[i]);
            else if (grid[i] > local[i] && local[i] && grid[i] % local[i])
                boxes *= 2; // Full and partial boxes in Engine::prepare_regions.
        }
        append({1, indirect ? UINT64_MAX : count, boxes});
    }
};

enum class Mode { off, automatic, always };

inline uint64_t limit(const char* text, uint64_t fallback)
{
    if (!text)
        return fallback;
    const auto end = text + std::string_view(text).size();
    uint64_t value = 0;
    const auto parsed = std::from_chars(text, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end && value ? value : fallback;
}

inline bool splitWindow(bool merge)
{
    const char* value = std::getenv("PIANO_DIRECT_SPLIT_WINDOW");
    static const bool enabled = value && std::string_view(value) == "1";
    return merge && enabled;
}

struct Policy {
    Mode mode;
    uint64_t threads, dispatches;

    static Policy read(bool merge)
    {
        const char* value = std::getenv("PIANO_DIRECT_COALESCE_COMMANDS");
        const std::string_view option = value ? value : "auto";
        const auto mode = !merge ? Mode::off : option == "1" ? Mode::always :
                          option == "auto" ? Mode::automatic : Mode::off;
        return {mode, limit(std::getenv("PIANO_DIRECT_COALESCE_MAX_THREADS"), 65536),
                      limit(std::getenv("PIANO_DIRECT_COALESCE_MAX_DISPATCHES"), 8)};
    }

    bool eligible(const Work& work, bool observed) const
    {
        return !observed && mode != Mode::off && work.dispatch_count &&
               (mode == Mode::always ||
                (work.dispatch_count < dispatches && work.estimated_threads < threads));
    }

    // Include the tiny command that crosses the aggregate thread threshold,
    // then issue the group before looking for any further followers.
    bool extend(Work& pending, const Work& next, bool observed, uint64_t ibLimit) const
    {
        if (!eligible(next, observed) || pending.dispatch_count >= ibLimit ||
            next.dispatch_count > ibLimit - pending.dispatch_count ||
            (mode == Mode::automatic && pending.estimated_threads >= threads))
            return false;
        pending.append(next);
        return true;
    }
};

} // namespace direct_coalesce
