/* SPDX-License-Identifier: MIT */
#pragma once

#include "../cache/DirectShaderCache.hpp"
#include "DirectRenderEngine.hpp"

#include <condition_variable>
#include <exception>
#include <functional>
#include <list>
#include <map>
#include <mutex>

namespace piano::a830::render::detail {

DirectShaderCache::Options render_cache_options();

struct PipelinePrograms;

class PipelineCache {
public:
    struct Entry {
        std::shared_ptr<const gfx::DirectGraphicsPipeline> pipeline;
        std::shared_ptr<PipelinePrograms> programs;
        uint64_t bytes = 0;
        bool compiled = false, translated = false;
    };

    // Match the memory allowance of the shader artifact cache. Charge live
    // compiler storage (estimated for NIR) and the page-rounded program BO.
    explicit PipelineCache(uint64_t budget = 64u << 20) : budget_(budget) {}
    Entry get(DirectShaderKey key, bool require_hit, const std::function<Entry()>& compile);
    PipelineCacheStats stats(bool try_only = false) const;

private:
    struct Flight;
    using Lru = std::list<std::shared_ptr<Flight>>;
    struct Flight {
        DirectShaderKey key;
        Lru::iterator position;
        std::condition_variable ready;
        Entry result;
        std::exception_ptr failure;
        bool require_hit;
    };

    std::unique_lock<std::mutex> lock_index();
    void prune(Lru& retired);

    const uint64_t budget_;
    mutable std::mutex mutex_;
    Lru lru_;
    std::map<std::array<uint8_t, 32>, std::shared_ptr<Flight>> index_;
    PipelineCacheStats stats_;
};

// The graphics-native callback is synchronous. Narrow its cache context to
// this compile, so standalone gfx callers continue to compile normally.
class RenderCacheScope {
public:
    RenderCacheScope(DirectShaderCache& cache, DirectShaderKey key, bool native_only = false);
    ~RenderCacheScope();
    RenderCacheScope(const RenderCacheScope&) = delete;
    RenderCacheScope& operator=(const RenderCacheScope&) = delete;

    DirectShaderCache& cache;
    DirectShaderKey key;
    void publish() noexcept;

    const bool native_only;
    bool require_hit = false;
    bool compiled = false, translated = false;
    std::vector<std::byte> air, compiled_native;
    std::span<const std::byte> native;
    std::shared_ptr<const DirectCachedShader> artifact;
};

} // namespace piano::a830::render::detail
