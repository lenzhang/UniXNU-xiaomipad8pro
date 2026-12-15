/* SPDX-License-Identifier: MIT */
#pragma once

#include "../cache/DirectShaderCache.hpp"

namespace piano::a830::render::detail {

DirectShaderCache::Options render_cache_options();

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
