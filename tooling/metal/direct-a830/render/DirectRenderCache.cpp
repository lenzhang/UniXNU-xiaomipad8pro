/* SPDX-License-Identifier: MIT */
#include "DirectRenderCache.hpp"

#include <cstdlib>

namespace {
thread_local piano::a830::render::detail::RenderCacheScope* active_cache = nullptr;
}

namespace piano::a830::render::detail {

DirectShaderCache::Options render_cache_options()
{
    DirectShaderCache::Options options;
    if (const auto* path = std::getenv("PIANO_DIRECT_RENDER_CACHE_DIR"))
        options.directory = path;
    return options;
}

RenderCacheScope::RenderCacheScope(DirectShaderCache& cache, DirectShaderKey key)
    : cache(cache), key(key)
{
    active_cache = this;
}

RenderCacheScope::~RenderCacheScope() { active_cache = nullptr; }

} // namespace piano::a830::render::detail

extern "C" const void* piano_render_cache_read(size_t* length) noexcept
{
    if (!active_cache)
        return nullptr;
    try {
        auto& artifact = active_cache->artifact;
        artifact = active_cache->cache.load(active_cache->key);
        if (artifact) {
            *length = artifact->binary().size();
            return artifact->binary().data();
        }
    } catch (...) {
        // The pipeline can still compile if the cache is unavailable.
    }
    return nullptr;
}

extern "C" void piano_render_cache_miss() noexcept
{
    if (active_cache)
        active_cache->compiled = true;
}

extern "C" void piano_render_cache_write(const void* bytes, size_t length) noexcept
{
    if (!active_cache)
        return;
    // DirectShaderCache supplies the digest, atomic write and LRU envelope.
    // The graphics-specific key domain carries Mesa's serialized graphics
    // artifact in its payload. Graphics code never consumes compute metadata.
    piano_direct_shader entry{};
    entry.binary = const_cast<void*>(bytes);
    entry.binary_bytes = uint32_t(length);
    entry.subgroup_size = 64;
    entry.local[0] = entry.local[1] = entry.local[2] = 1;
    entry.region_offset = UINT32_MAX;
    try {
        active_cache->cache.store(active_cache->key, entry);
    } catch (...) {
        // Cache failures do not invalidate an already compiled pipeline.
    }
}
