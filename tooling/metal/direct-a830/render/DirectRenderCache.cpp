/* SPDX-License-Identifier: MIT */
#include "DirectRenderCache.hpp"
#include "../gfx/air.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

using piano::a830::render::detail::RenderCacheScope;

extern "C" int piano_render_translate_air(const uint8_t*, size_t, const uint8_t*, size_t,
                                           const char*, const char*, const gfx_air_options*,
                                           gfx_air_consumer, void*, char*, size_t);

namespace {

constexpr uint32_t artifact_version = 2;
constexpr size_t max_artifact_bytes = 16u << 20;
thread_local RenderCacheScope* active_cache = nullptr;

template<class T>
void append(std::vector<std::byte>& out, std::span<const T> values)
{
    if (values.size() > UINT32_MAX || values.size_bytes() > max_artifact_bytes - out.size() ||
        sizeof(uint32_t) > max_artifact_bytes - out.size() - values.size_bytes())
        throw std::length_error("graphics cache artifact exceeds the resource limit");
    const auto count = uint32_t(values.size());
    const auto size = std::as_bytes(std::span(&count, 1));
    out.insert(out.end(), size.begin(), size.end());
    auto raw = std::as_bytes(values);
    out.insert(out.end(), raw.begin(), raw.end());
}

template<class T>
void append(std::vector<std::byte>& out, const T& value)
{
    append(out, std::span(&value, 1));
}

class Reader {
public:
    explicit Reader(std::span<const std::byte> disk) : remaining_(disk) {}

    template<class T>
    std::vector<T> read()
    {
        const auto bytes = bytes_for(sizeof(T));
        std::vector<T> result(bytes.size() / sizeof(T));
        if (!bytes.empty())
            std::memcpy(result.data(), bytes.data(), bytes.size());
        return result;
    }

    std::span<const std::byte> bytes_for(size_t stride)
    {
        if (remaining_.size() < sizeof(uint32_t))
            throw std::runtime_error("truncated graphics cache field");
        uint32_t count;
        std::memcpy(&count, remaining_.data(), sizeof(count));
        remaining_ = remaining_.subspan(sizeof(count));
        if (count > remaining_.size() / stride)
            throw std::runtime_error("truncated graphics cache payload");
        const auto bytes = remaining_.first(count * stride);
        remaining_ = remaining_.subspan(bytes.size());
        return bytes;
    }

    bool empty() const { return remaining_.empty(); }

private:
    std::span<const std::byte> remaining_;
};

void pack_stage(std::vector<std::byte>& bytes, const gfx_air_stage& stage)
{
    append(bytes, std::span(stage.words, stage.word_count));
    append(bytes, std::span(stage.entry, std::strlen(stage.entry) + 1));
    append(bytes, std::span(stage.resources, stage.resource_count));
    append(bytes, std::span(stage.push, stage.push_count));
    append(bytes, std::span(stage.arguments, stage.argument_count));
    append(bytes, std::span(stage.spec, stage.spec_count));
    append(bytes, std::span(stage.blob, stage.blob_bytes));
    const std::array info{stage.bindings, stage.writes, stage.heap_slots, stage.force_sample_shading};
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
        if (words.empty() || entry.empty() || entry.back() != '\0' || info.size() != 4 ||
            attributes.size() != std::size(stage.attributes))
            throw std::runtime_error("invalid linked shader cache metadata");
        stage = {words.data(), words.size(), entry.data(), resources.data(), resources.size(),
                 push.data(), push.size(), arguments.data(), arguments.size(), specs.data(), specs.size(),
                 blob.data(), blob.size(), info[0], info[1], info[2], info[3], {}};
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
            pack_stage(bytes, *vertex);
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

void RenderCacheScope::publish() noexcept
{
    if (air.empty() || compiled_native.empty())
        return;
    // The texture/linkage ABI and Mesa's native variants share one atomic
    // cache record. The compute metadata in the envelope is never consumed
    // by the renderer. Distinct key domains keep graphics out of compute.
    try {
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
                const Stage vertex_stage(reader), fragment_stage(reader);
                active_cache->native = reader.bytes_for(1);
                if (reader.empty() && !active_cache->native.empty())
                    return consume(context, &vertex_stage.stage, &fragment_stage.stage);
            }
        }
    } catch (...) {
        // A malformed/unavailable cache entry follows normal AIR translation.
    }
    active_cache->native = {};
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

extern "C" void piano_render_cache_miss() noexcept
{
    if (active_cache)
        active_cache->compiled = true;
}

extern "C" void piano_render_cache_write(const void* bytes, size_t length) noexcept
{
    if (!active_cache || active_cache->air.empty() || length > max_artifact_bytes)
        return;
    try {
        const auto raw = std::span(static_cast<const std::byte*>(bytes), length);
        active_cache->compiled_native.assign(raw.begin(), raw.end());
    } catch (...) {
    }
}
