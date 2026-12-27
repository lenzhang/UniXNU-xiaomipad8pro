/* SPDX-License-Identifier: MIT */
// Use the transport's actual expiry loop and cache search. Virtual time and
// in-memory tokens replace the timer, allocations, queue and kernel.
#include <chrono>
#include <list>
namespace pool {
using namespace std::chrono_literals;
struct Allocation { uint64_t mapped = 4096, address = 0; };
enum class TransientReuse { Fresh, Cached };
struct TransientCredit {
    using Clock = std::chrono::steady_clock;
#include "period.inc"
};
struct Device {
    struct PooledTransient {
        std::shared_ptr<Allocation> bo;
        TransientCredit::Clock::time_point recycled_at;
    };
    std::list<PooledTransient> transient_pool;
    uint64_t transient_pool_bytes = 0;
    std::mutex transient_pool_mutex;

    void put(std::chrono::milliseconds stamp) {
        transient_pool.push_back({std::make_shared<Allocation>(), TransientCredit::Clock::time_point(stamp)});
        transient_pool_bytes += 4096;
    }
    void expire(TransientCredit::Clock::time_point now) {
        std::list<PooledTransient> victims;
        std::lock_guard lock(transient_pool_mutex);
#include "expire.inc"
    }
    bool hit() {
        constexpr bool single_ib = false;
        constexpr auto reuse = TransientReuse::Cached;
        const uint64_t rounded = 4096;
#include "take.inc"
        return bool(take_cached());
    }
};

// CompositorCostHost's editor frame. Compare CPU lookup work in the same
// encoder order with and without a warm pool. A token is a synthetic request,
// not a prediction of the real driver's allocation count.
struct Work {
    unsigned renders = 0, kernels = 0, reached = 0, inspected = 0;
    bool operator==(const Work&) const = default;
};
static Work editor(unsigned alive, bool queue, std::chrono::milliseconds idle)
{
    Device pool;
    pool.put(0ms);
    pool.expire(TransientCredit::Clock::time_point(idle));
    unsigned misses = 0;
    Work work;
    std::vector<NAMDirectTexture*> textures;
    auto set = std::make_shared<Memory>();
    for (unsigned i = 0; i < alive; ++i) {
        auto* t = texture({0x100000u + i * 64, 0, 0, 64});
        textures.push_back(t);
        if (queue)
            set->ranges.push_back(t.directRange);
    }
    DirectReach reach({{set, true}});
    DirectArgumentHandles layout;
    for (unsigned i = 0; i < 8; ++i)
        layout.places.push_back({0, i * 8});
    for (unsigned e = 0; e < 60; ++e) {
        misses += !pool.hit();
        const bool compute = e % 15 == 14;
        work.kernels += compute;
        work.renders += !compute;
        uint64_t words[8];
        auto* declared = [NSMutableSet set];
        for (unsigned i = 0; i < 8; ++i) {
            auto* t = textures[e * 8 + i];
            words[i] = t.argumentID;
            if (!queue)
                [declared addObject:t];
        }
        const auto& implied = reach.through(declared);
        work.reached += declared.count + implied.size();
        std::unordered_set<uint64_t> ids;
        for (NAMDirectTexture* t in declared)
            ids.insert(t.argumentID);
        for (NAMDirectTexture* t : implied)
            ids.insert(t.argumentID);
        auto* bytes = [NSData dataWithBytes:words length:sizeof(words)];
        // Four dispatches or eight draws with unchanged pipeline and bindings
        // (one render inspection per state).
        for (int i = 0; i < (compute ? 4 : 1); ++i)
            directCountUnreachable(layout, [&](unsigned) { return DirectBoundArguments{nil, bytes, 0}; },
                [&](uint64_t id) { work.inspected += ids.contains(id); return ids.contains(id); },
                compute ? gDirectReach.unreachableKernel : gDirectReach.unreachableDraw);
        pool.put(idle);
    }
    check(misses == (idle >= 250ms ? 1u : 0u), "pool state changes first synthetic request only");
    return work;
}
static void run()
{
    Device split;
    split.put(0ms);
    split.put(1ms);
    split.expire(TransientCredit::Clock::time_point(250ms));
    check(split.transient_pool_bytes == 4096 && split.hit() && !split.hit(), "inclusive expiry, younger token retained");
    for (const auto& [live, queue] : {std::pair{2000u, false}, {500u, false}, {500u, true}}) {
        Work warm, cold;
        @autoreleasepool { warm = editor(live, queue, 249ms); }
        @autoreleasepool { cold = editor(live, queue, 250ms); }
        check(warm == cold, "same work after retirement");
        check(warm == Work{56, 4, queue ? 30000u : 480u, 576}, "editor frame shape");
    }
}
} // namespace pool
