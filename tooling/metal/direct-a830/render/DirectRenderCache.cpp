/* SPDX-License-Identifier: MIT */
#include "DirectRenderCache.hpp"
#include "../gfx/air.h"
#include "../cache/Artifact.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <stdexcept>

using piano::a830::render::detail::RenderCacheScope;

extern "C" int piano_render_translate_air(const uint8_t*, size_t, const uint8_t*, size_t,
                                           const char*, const char*, const gfx_air_options*,
                                           gfx_air_consumer, void*, char*, size_t);

namespace {

// 4: a stage carries its vertex amplification (amplified pipelines, 2026-12-19).
// 5: and whether its function stores no memory (read-only root tables, 2026-12-20).
// 6: and whether its blend may read a second colour output (dual-source blending, 2026-12-23).
constexpr uint32_t artifact_version = 6;
using namespace piano::a830::artifact;
thread_local RenderCacheScope* active_cache = nullptr;

void pack_stage(std::vector<std::byte>& bytes, const gfx_air_stage& stage)
{
    append(bytes, std::span(stage.words, stage.word_count));
    append(bytes, std::span(stage.entry, std::strlen(stage.entry) + 1));
    append(bytes, std::span(stage.resources, stage.resource_count));
    append(bytes, std::span(stage.push, stage.push_count));
    append(bytes, std::span(stage.arguments, stage.argument_count));
    append(bytes, std::span(stage.spec, stage.spec_count));
    append(bytes, std::span(stage.blob, stage.blob_bytes));
    const std::array info{stage.bindings, stage.writes, stage.heap_slots, stage.force_sample_shading,
                          stage.amplification, stage.no_memory_writes, stage.second_output};
    append(bytes, std::span<const uint32_t>(info));
    append(bytes, std::span<const uint32_t>(stage.attributes));
}

struct Stage {
    explicit Stage(Reader& reader)
        : words(reader.read<uint32_t>()), entry(reader.read<char>()),
          resources(reader.read<gfx_air_resource>()), push(reader.read<gfx_air_word>()),
          arguments(reader.read<gfx_air_word>()), specs(reader.read<gfx_air_spec>()),
          blob(reader.read<uint8_t>()), info(reader.read<uint32_t>()), attributes(reader.read<uint32_t>())
    {
        if (words.empty() || entry.empty() || entry.back() != '\0' || info.size() != 7 ||
            attributes.size() != std::size(stage.attributes))
            throw std::runtime_error("invalid linked shader cache metadata");
        stage = {words.data(), words.size(), entry.data(), resources.data(), resources.size(),
                 push.data(), push.size(), arguments.data(), arguments.size(), specs.data(), specs.size(),
                 blob.data(), blob.size(), info[0], info[1], info[2], info[3], {}, info[4], info[5], info[6]};
        std::ranges::copy(attributes, stage.attributes);
    }

    std::vector<uint32_t> words;
    std::vector<char> entry;
    std::vector<gfx_air_resource> resources;
    std::vector<gfx_air_word> push, arguments;
    std::vector<gfx_air_spec> specs;
    std::vector<uint8_t> blob;
    std::vector<uint32_t> info, attributes;
    gfx_air_stage stage{};
};

struct Callback {
    gfx_air_consumer consume;
    void* context;

    static int save(void* ptr, const gfx_air_stage* vertex, const gfx_air_stage* fragment)
    {
        const auto& callback = *static_cast<Callback*>(ptr);
        try {
            auto& bytes = active_cache->air;
            append(bytes, artifact_version);
            const uint32_t has_fragment = fragment != nullptr ? 1u : 0u;
            append(bytes, has_fragment);
            pack_stage(bytes, *vertex);
            if (fragment)
                pack_stage(bytes, *fragment);
        } catch (...) {
            active_cache->air.clear();
        }
        return callback.consume(callback.context, vertex, fragment);
    }
};

} // namespace

namespace piano::a830::render::detail {

DirectShaderCache::Options render_cache_options()
{
    return DirectShaderCache::user_options(true);
}

RenderCacheScope::RenderCacheScope(DirectShaderCache& cache, DirectShaderKey key, bool native_only)
    : cache(cache), key(key), native_only(native_only)
{
    // Draw variants share the base pipeline's immutable linked stages.
    if (native_only) {
        artifact = cache.load(key);
        if (artifact)
            native = artifact->binary();
    }
    active_cache = this;
}

RenderCacheScope::~RenderCacheScope() { active_cache = nullptr; }

void RenderCacheScope::publish() noexcept
{
    if ((!native_only && air.empty()) || compiled_native.empty())
        return;
    // The texture/linkage ABI and Mesa's native variants share one atomic
    // cache record. The compute metadata in the envelope is never consumed
    // by the renderer. Distinct key domains keep graphics out of compute.
    try {
        if (native_only)
            air = std::move(compiled_native);
        else
            append(air, std::span<const std::byte>(compiled_native));
        piano_direct_shader entry{};
        entry.binary = air.data();
        entry.binary_bytes = uint32_t(air.size());
        entry.subgroup_size = 64;
        entry.local[0] = entry.local[1] = entry.local[2] = 1;
        entry.region_offset = UINT32_MAX;
        cache.store(key, entry);
    } catch (...) {
        // An unavailable cache does not invalidate a compiled pipeline.
    }
}

} // namespace piano::a830::render::detail

extern "C" int piano_render_cached_translate_air(
    const uint8_t* vs, size_t vs_bytes, const uint8_t* fs, size_t fs_bytes,
    const char* vertex, const char* fragment, const gfx_air_options* options,
    gfx_air_consumer consume, void* context, char* error, size_t capacity)
{
    if (!active_cache)
        return piano_render_translate_air(vs, vs_bytes, fs, fs_bytes, vertex, fragment,
                                          options, consume, context, error, capacity);
    try {
        active_cache->artifact = active_cache->cache.load(active_cache->key);
        if (active_cache->artifact) {
            Reader reader(active_cache->artifact->binary());
            if (reader.read<uint32_t>() == std::vector<uint32_t>{artifact_version}) {
                const auto flags = reader.read<uint32_t>();
                if (flags.size() == 1 && flags[0] <= 1) {
                    const Stage vertex_stage(reader);
                    std::optional<Stage> fragment_stage;
                    if (flags[0])
                        fragment_stage.emplace(reader);
                    active_cache->native = reader.bytes_for(1);
                    if (reader.empty() && !active_cache->native.empty())
                        return consume(context, &vertex_stage.stage,
                                       fragment_stage ? &fragment_stage->stage : nullptr);
                }
            }
        }
    } catch (...) {
        // A malformed/unavailable cache entry follows normal AIR translation.
    }
    active_cache->native = {};
    if (active_cache->require_hit) {
        std::snprintf(error, capacity, "Direct render binary archive artifact is unavailable");
        return -1;
    }
    active_cache->translated = true;
    Callback callback{consume, context};
    return piano_render_translate_air(vs, vs_bytes, fs, fs_bytes, vertex, fragment, options,
                                      Callback::save, &callback, error, capacity);
}

extern "C" const void* piano_render_cache_read(size_t* length) noexcept
{
    if (!active_cache || active_cache->native.empty())
        return nullptr;
    *length = active_cache->native.size();
    return active_cache->native.data();
}

extern "C" bool piano_render_cache_miss() noexcept
{
    if (active_cache && active_cache->require_hit)
        return false;
    if (active_cache)
        active_cache->compiled = true;
    return true;
}

extern "C" void piano_render_cache_write(const void* bytes, size_t length) noexcept
{
    if (!active_cache || (!active_cache->native_only && active_cache->air.empty()) ||
        length > max_artifact_bytes)
        return;
    try {
        const auto raw = std::span(static_cast<const std::byte*>(bytes), length);
        active_cache->compiled_native.assign(raw.begin(), raw.end());
    } catch (...) {
    }
}
